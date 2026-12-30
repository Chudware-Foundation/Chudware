// Grid (Lee/A*) PCB autorouter — implementation. See autoroute.h.
// OCCT-free; pure JSON / grid / graph.

#include "ecad/autoroute.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "ecad/drc.h"
#include "ecad/schema.h"
#include "ecad/zonefill.h"

namespace chudware::ecad {

using nlohmann::json;

namespace {

// ── tunables ────────────────────────────────────────────────────────────────────
constexpr double DEFAULT_PITCH = 0.25;
constexpr long MAX_GRID_CELLS = 600000;  // 45 x 30 mm at 0.05 mm
constexpr double VIA_COST = 12.0;
constexpr double BEND_COST = 0.6;
constexpr double HV_BIAS = 0.35;
constexpr double DEFAULT_VIA_DIAMETER = 0.8;
constexpr double DEFAULT_VIA_DRILL = 0.4;
constexpr int DEFAULT_RIPUP_PASSES = 2;
constexpr int NEGOTIATION_ROUNDS_PER_PASS = 4;
constexpr double DEFAULT_DIFF_GAP = 0.2;
constexpr double DEFAULT_LENGTH_TOL = 0.2;
constexpr int MAX_MEANDER_TEETH = 200;
constexpr double DEFAULT_TIME_BUDGET_S = 60.0;
constexpr double DEFAULT_POWER_WIDTH = 0.4;
constexpr int STITCH_ROUNDS = 3;
constexpr double MIN_FINE_PITCH = 0.08;  // the fine pass stops halving below this
constexpr int STALE_ROUNDS = 5;  // negotiation rounds without a better legal state before stopping
// Extra cost per cell of a track in another net's pour on an inner signal layer (#439): the
// pour is that net's only copper there, and tracks across it cut it into islands. Above
// HV_BIAS, so a run on an outer layer against its preferred direction still costs less;
// low enough that the pour layer takes the routes the outer layers have no room for.
constexpr double DEFAULT_POUR_COST = 0.5;
constexpr double POUR_REPAIR_FACTOR = 10.0;  // the cost when nets are rerouted off a split pour
constexpr int POUR_REPAIR_ROUNDS = 2;  // the second at 3x; a third won 3 airwires in 28 s

// Floor applied on top of net-class / rules clearance (opts min_clearance /
// min_clearance_mm). Scoped to one autoroute() / route_diff_pair() call.
thread_local double g_clearance_floor = 0.0;

constexpr double kEps = 1e-9;

using Point = std::pair<double, double>;
using Layers = std::vector<std::vector<char>>;

double getf(const json& v, double dflt = 0.0) {
    return v.is_number() ? v.get<double>() : dflt;
}

double dist(const Point& a, const Point& b) {
    return std::hypot(a.first - b.first, a.second - b.second);
}

double clamp01(double t) { return t < 0.0 ? 0.0 : (t > 1.0 ? 1.0 : t); }

double py_round(double x) { return std::nearbyint(x); }

double py_round_n(double x, int ndigits) {
    double scale = std::pow(10.0, ndigits);
    return std::nearbyint(x * scale) / scale;
}

double round4(double v) { return py_round_n(v, 4); }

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

int n_cu_of(const json& board) {
    int n = 2;
    if (board.contains("stackup") && board["stackup"].is_object() &&
        board["stackup"].contains("copper_layers") && board["stackup"]["copper_layers"].is_number())
        n = board["stackup"]["copper_layers"].get<int>();
    return n;
}

std::vector<std::string> copper_layer_ids(const json& board) {
    return schema::copper_layer_ids(n_cu_of(board));
}

// ── net-class / width / clearance helpers ───────────────────────────────────────
json net_class(const json& board, const json& net) {
    const json* classes = nullptr;
    if (board.contains("net_classes") && board["net_classes"].is_object())
        classes = &board["net_classes"];
    json cls_name(nullptr);
    if (board.contains("nets") && board["nets"].is_array()) {
        for (const auto& n : board["nets"]) {
            if (n.is_object() && n.contains("name") && n["name"] == net) {
                cls_name = n.contains("class") ? n["class"] : json(nullptr);
                break;
            }
        }
    }
    if (classes && cls_name.is_string() && classes->contains(cls_name.get<std::string>()))
        return (*classes)[cls_name.get<std::string>()];
    if (classes && classes->contains("default")) return (*classes)["default"];
    return json::object();
}

double track_width(const json& board, const json& net) {
    json nc = net_class(board, net);
    if (nc.contains("track_width")) return getf(nc["track_width"]);
    double dflt = 0.15;
    if (board.contains("rules") && board["rules"].is_object() &&
        board["rules"].contains("track_width_min"))
        dflt = getf(board["rules"]["track_width_min"], 0.15);
    return dflt;
}

std::pair<double, double> via_dims(const json& board, const json& net) {
    json nc = net_class(board, net);
    double dia = nc.contains("via_diameter") ? getf(nc["via_diameter"]) : DEFAULT_VIA_DIAMETER;
    double drill = nc.contains("via_drill") ? getf(nc["via_drill"]) : DEFAULT_VIA_DRILL;
    return {dia, drill};
}

// The net class's clearance over the board's, which is a floor under every class as in KiCad.
double clearance_of(const json& board, const json& net) {
    json nc = net_class(board, net);
    const bool board_rule = board.contains("rules") && board["rules"].is_object() &&
                            board["rules"].contains("clearance");
    const double board_clearance = board_rule ? getf(board["rules"]["clearance"], 0.2) : 0.0;
    double base = board_rule ? board_clearance : 0.2;
    if (nc.contains("clearance")) base = std::max(getf(nc["clearance"]), board_clearance);
    return std::max(base, g_clearance_floor);
}

double diff_gap_of(const json& board, const json& net, const json& override_) {
    if (!override_.is_null()) return getf(override_);
    json nc = net_class(board, net);
    if (nc.contains("diff_gap")) return getf(nc["diff_gap"]);
    return DEFAULT_DIFF_GAP;
}

// Supply and return rails by name: they carry the board's current, so they get a wider
// track than the signal default when there is room for it.
bool is_power_name(const std::string& full) {
    // KiCad names a net by its sheet path ("/VM", "/power/3V3"): the last part is the name
    const std::string name = full.substr(full.find_last_of('/') == std::string::npos
                                             ? 0
                                             : full.find_last_of('/') + 1);
    static const std::regex pat(
        R"(^(\+.*|-?\d+V\d*\w*|V(CC|DD|EE|SS|IN|BUS|USB|BAT|SYS|OUT|MOT|LED|PWR|REG|CORE|DC)\w*|[ADPS]?GND\w*|PWR\w*|VM)$)",
        std::regex::icase);
    return std::regex_match(name, pat);
}

// Per-net routing rules, resolved once per call (net_class() rescans the nets array).
struct NetRule {
    double width = 0.15;
    double clearance = 0.2;
    double via_dia = DEFAULT_VIA_DIAMETER;
    double via_drill = DEFAULT_VIA_DRILL;
    bool explicit_width = false;  // the net's own class sets track_width
    bool power = false;
};

struct Rules {
    const json& board;
    std::map<std::string, NetRule> cache;
    explicit Rules(const json& b) : board(b) {}
    const NetRule& of(const std::string& net) {
        auto it = cache.find(net);
        if (it != cache.end()) return it->second;
        NetRule r;
        const json jn(net);
        r.width = track_width(board, jn);
        std::tie(r.via_dia, r.via_drill) = via_dims(board, jn);
        r.clearance = clearance_of(board, jn);
        // a class of its own (not "default") that sets a width is the designer's call
        if (board.contains("nets") && board["nets"].is_array())
            for (const auto& n : board["nets"])
                if (n.is_object() && n.value("name", std::string()) == net) {
                    const std::string cls = n.value("class", std::string());
                    if (!cls.empty() && cls != "default" &&
                        net_class(board, jn).contains("track_width"))
                        r.explicit_width = true;
                    break;
                }
        r.power = is_power_name(net);
        return cache.emplace(net, r).first->second;
    }
};

// ── id counter ──────────────────────────────────────────────────────────────────
struct IdCounter {
    std::string prefix;
    long n = 0;
    IdCounter(const json& board, const std::string& pfx, const std::string& key) : prefix(pfx) {
        std::regex pat("^" + pfx + "([0-9]+)$");
        if (board.contains(key) && board[key].is_array()) {
            for (const auto& it : board[key]) {
                if (it.is_object() && it.contains("id") && it["id"].is_string()) {
                    std::smatch m;
                    std::string id = it["id"].get<std::string>();
                    if (std::regex_match(id, m, pat)) n = std::max(n, std::stol(m[1].str()));
                }
            }
        }
    }
    std::string next() {
        ++n;
        return prefix + std::to_string(n);
    }
};

// ── shape helpers ───────────────────────────────────────────────────────────────
// Distance from `p` to the copper edge of `sh` (0 inside).
double shape_dist(const Shape& sh, const Point& p) {
    if (sh.kind.empty()) return std::numeric_limits<double>::infinity();
    switch (sh.kind[0]) {
        case 'c':
            return std::max(dist(sh.center, p) - sh.margin, 0.0);
        case 's':
            return std::max(point_seg_dist(p, sh.p1, sh.p2) - sh.margin, 0.0);
        default:  // a pad polygon
            return point_shape_distance(sh, p);
    }
}

void shape_bbox(const Shape& sh, double& x0, double& y0, double& x1, double& y1) {
    if (sh.kind[0] == 'c') {
        x0 = sh.center.first - sh.margin;
        y0 = sh.center.second - sh.margin;
        x1 = sh.center.first + sh.margin;
        y1 = sh.center.second + sh.margin;
    } else if (sh.kind[0] == 's') {
        x0 = std::min(sh.p1.first, sh.p2.first) - sh.margin;
        x1 = std::max(sh.p1.first, sh.p2.first) + sh.margin;
        y0 = std::min(sh.p1.second, sh.p2.second) - sh.margin;
        y1 = std::max(sh.p1.second, sh.p2.second) + sh.margin;
    } else {
        x0 = sh.center.first - sh.half.first;
        y0 = sh.center.second - sh.half.second;
        x1 = sh.center.first + sh.half.first;
        y1 = sh.center.second + sh.half.second;
    }
}

// Distance from the segment a-b (a centreline) to the copper edge of `sh` (0 on contact).
double segment_shape_dist(const Shape& sh, const Point& a, const Point& b) {
    if (sh.kind.empty()) return std::numeric_limits<double>::infinity();
    switch (sh.kind[0]) {
        case 'c':
            return std::max(point_seg_dist(sh.center, a, b) - sh.margin, 0.0);
        case 's':
            return std::max(seg_seg_dist(a, b, sh.p1, sh.p2) - sh.margin, 0.0);
        default: {  // a convex pad polygon grown by its margin
            double d = std::min(point_shape_distance(sh, a), point_shape_distance(sh, b));
            if (d <= 0.0) return 0.0;
            const size_t n = sh.poly.size();
            for (size_t i = 0; i < n; ++i) {
                const Point& c = sh.poly[i];
                if (n > 1 && segs_intersect(a, b, c, sh.poly[(i + 1) % n])) return 0.0;
                d = std::min(d, std::max(point_seg_dist(c, a, b) - sh.margin, 0.0));
            }
            return d;
        }
    }
}

// Edge-to-edge distance between two routed copper items (segments and circles).
double copper_gap(const Shape& a, const Shape& b) {
    const bool as = a.kind == "seg", bs = b.kind == "seg";
    if (as && bs) return seg_seg_dist(a.p1, a.p2, b.p1, b.p2) - a.margin - b.margin;
    if (as) return point_seg_dist(b.center, a.p1, a.p2) - a.margin - b.margin;
    if (bs) return point_seg_dist(a.center, b.p1, b.p2) - a.margin - b.margin;
    return dist(a.center, b.center) - a.margin - b.margin;
}

bool track_shape_of(const json& t, Shape& out) {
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
    else
        out.layers.insert(std::string());
    out.item_id = t.value("id", std::string());
    out.p1 = p1;
    out.p2 = p2;
    out.margin = width / 2.0;
    out.loc = {(p1.first + p2.first) / 2.0, (p1.second + p2.second) / 2.0};
    return true;
}

void via_shape_of(const json& v, int n_cu, Shape& out) {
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

// ── board bbox ──────────────────────────────────────────────────────────────────
std::tuple<double, double, double, double> board_bbox(const json& board) {
    std::vector<double> xs, ys;
    auto edges = outline_segments(board);
    for (const auto& [a, b] : edges) {
        xs.push_back(a.first);
        xs.push_back(b.first);
        ys.push_back(a.second);
        ys.push_back(b.second);
    }
    if (xs.empty()) {
        for (const auto& sh : copper_shapes(board)) {
            double x0, y0, x1, y1;
            shape_bbox(sh, x0, y0, x1, y1);
            xs.push_back(x0);
            xs.push_back(x1);
            ys.push_back(y0);
            ys.push_back(y1);
        }
        if (xs.empty()) return {0.0, 0.0, 1.0, 1.0};
        double pad = 2.0;
        double mnx = *std::min_element(xs.begin(), xs.end());
        double mxx = *std::max_element(xs.begin(), xs.end());
        double mny = *std::min_element(ys.begin(), ys.end());
        double mxy = *std::max_element(ys.begin(), ys.end());
        return {mnx - pad, mny - pad, mxx + pad, mxy + pad};
    }
    return {*std::min_element(xs.begin(), xs.end()), *std::min_element(ys.begin(), ys.end()),
            *std::max_element(xs.begin(), xs.end()), *std::max_element(ys.begin(), ys.end())};
}

bool point_in_outline(const Point& p, const std::vector<std::pair<Point, Point>>& edges) {
    double x = p.first, y = p.second;
    bool inside = false;
    for (const auto& [a, b] : edges) {
        double x1 = a.first, y1 = a.second, x2 = b.first, y2 = b.second;
        if ((y1 > y) != (y2 > y)) {
            double xint = x1 + (y - y1) * (x2 - x1) / (y2 - y1);
            if (x < xint) inside = !inside;
        }
    }
    return inside;
}

// ── the obstacle grid ───────────────────────────────────────────────────────────
// A uniform grid per copper layer. The board's own copper (pads, plus whatever tracks and
// vias it already has) is indexed once; per-net blocked maps are stamped from it on demand.
struct Grid {
    const json& board;
    Rules& rules;
    std::vector<std::string> layers;
    double minx, miny, maxx, maxy;
    double pitch;
    int nx, ny;
    std::vector<std::pair<Point, Point>> edges;
    double edge_clear;
    std::vector<std::vector<Shape>> static_by_layer;
    std::vector<char> outline_mask;  // inside the outline, edge clearance kept
    std::vector<float> edge_dist;     // distance of each cell from the board edge
    std::vector<Keepout> keepouts;    // KiCad rule areas
    // How many board shapes cover each cell and whether any does: a row per layer, then one
    // for all layers together.
    struct StaticCover {
        std::vector<std::vector<uint16_t>> counts;
        Layers any;
    };
    mutable std::map<std::pair<long, long>, StaticCover> static_covers;  // by halo, net clearance
    mutable std::vector<uint16_t> own;  // scratch for board_blocked(), zero between calls

    Grid(const json& b, Rules& r, double p) : board(b), rules(r), pitch(p) {
        layers = copper_layer_ids(board);
        keepouts = keepout_areas(board);
        auto [a, c, e, f] = board_bbox(board);
        minx = a;
        miny = c;
        maxx = e;
        maxy = f;
        minx = align_to_pads(minx, 0);
        miny = align_to_pads(miny, 1);
        nx = std::max(1, (int)py_round((maxx - minx) / pitch) + 1);
        ny = std::max(1, (int)py_round((maxy - miny) / pitch) + 1);
        edges = outline_segments(board);
        edge_clear = 0.0;
        if (board.contains("rules") && board["rules"].is_object() &&
            board["rules"].contains("edge_clearance"))
            edge_clear = getf(board["rules"]["edge_clearance"]);
        static_by_layer.resize(layers.size());
        for (const auto& sh : copper_shapes(board))
            for (size_t li = 0; li < layers.size(); ++li)
                if (sh.layers.count(layers[li])) static_by_layer[li].push_back(sh);
        build_outline_mask();
    }

    int cells() const { return nx * ny; }
    int n_layers() const { return (int)layers.size(); }
    int layer_index(const std::string& name) const {
        for (int i = 0; i < n_layers(); ++i)
            if (layers[i] == name) return i;
        return -1;
    }

    double clearance_of_net(const json& name) const {
        if (name.is_string()) return rules.of(name.get<std::string>()).clearance;
        return clearance_of(board, name);
    }

    // How much more room than `net` itself asks for the copper of `other` needs: two nets
    // keep the larger of their classes' clearances.
    double extra_clearance(const json& net, const json& other) const {
        return std::max(0.0, clearance_of_net(other) - clearance_of_net(net));
    }

    // Start the grid where its lines run through the centres of the finest pads. Beside a pad
    // of a fine-pitch part only the centre line keeps the clearance, so a grid that misses it
    // finds every way out blocked; a larger pad has room for any line.
    double align_to_pads(double origin, int axis) const {
        if (!(pitch > 0) || !board.contains("footprints") || !board["footprints"].is_array())
            return origin;
        std::vector<std::pair<double, double>> pads;  // narrow side, centre in cells
        double finest = std::numeric_limits<double>::infinity();
        for (const auto& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            for (const auto& pad : fp["pads"]) {
                if (!pad.contains("net") || !pad["net"].is_string() || !pad.contains("size") ||
                    !pad["size"].is_array() || pad["size"].size() < 2)
                    continue;
                const auto [wx, wy] = schema::pad_world(fp, pad);
                const double cells = ((axis == 0 ? wx : wy) - origin) / pitch;
                const double narrow = std::min(getf(pad["size"][0]), getf(pad["size"][1]));
                if (!std::isfinite(cells) || !(narrow > 0)) continue;
                pads.push_back({narrow, cells});
                finest = std::min(finest, narrow);
            }
        }
        std::map<long, int> votes;  // thousandths of a cell -> fine pads centred there
        for (const auto& [narrow, cells] : pads)
            if (narrow <= 1.25 * finest)
                ++votes[std::lround((cells - std::floor(cells)) * 1000.0) % 1000];
        long best = 0;
        for (const auto& [offset, count] : votes)
            if (count > votes[best]) best = offset;
        return origin + best / 1000.0 * pitch;
    }

    Point cell_xy(int ix, int iy) const { return {minx + ix * pitch, miny + iy * pitch}; }
    Point node_xy(int node) const {
        const int c = node % cells();
        return cell_xy(c % nx, c / nx);
    }
    std::pair<int, int> nearest_cell(const Point& p) const {
        int ix = (int)py_round((p.first - minx) / pitch);
        int iy = (int)py_round((p.second - miny) / pitch);
        ix = std::min(std::max(ix, 0), nx - 1);
        iy = std::min(std::max(iy, 0), ny - 1);
        return {ix, iy};
    }
    int idx(int ix, int iy) const { return iy * nx + ix; }
    int node(int layer, int ix, int iy) const { return layer * cells() + iy * nx + ix; }

    void build_outline_mask() {
        int n = nx * ny;
        if (edges.empty()) {
            outline_mask.assign(n, 1);
            edge_dist.assign(n, std::numeric_limits<float>::infinity());
            return;
        }
        outline_mask.assign(n, 0);
        edge_dist.assign(n, 0.f);
        for (int iy = 0; iy < ny; ++iy) {
            for (int ix = 0; ix < nx; ++ix) {
                Point p = cell_xy(ix, iy);
                if (!point_in_outline(p, edges)) continue;
                double d = std::numeric_limits<double>::infinity();
                for (const auto& [a, b] : edges) d = std::min(d, point_seg_dist(p, a, b));
                edge_dist[idx(ix, iy)] = (float)d;
                if (d < edge_clear) continue;
                outline_mask[idx(ix, iy)] = 1;
            }
        }
    }

    struct CellBox {
        int ix0, ix1, iy0, iy1;
    };

    // Count one more shape on every cell within `net_halo` (plus the pair's extra clearance)
    // of `sh`. Returns the box of cells it looked at.
    CellBox count_shape(std::vector<uint16_t>& row, const Shape& sh, const json& net,
                        double net_halo) const {
        const double halo = net_halo + extra_clearance(net, sh.net);
        double bx0, by0, bx1, by1;
        shape_bbox(sh, bx0, by0, bx1, by1);
        int ix0 = std::max(0, (int)std::floor((bx0 - halo - minx) / pitch));
        int ix1 = std::min(nx - 1, (int)std::ceil((bx1 + halo - minx) / pitch));
        int iy0 = std::max(0, (int)std::floor((by0 - halo - miny) / pitch));
        int iy1 = std::min(ny - 1, (int)std::ceil((by1 + halo - miny) / pitch));
        for (int iy = iy0; iy <= iy1; ++iy)
            for (int ix = ix0; ix <= ix1; ++ix)
                if (shape_dist(sh, cell_xy(ix, iy)) < halo) ++row[iy * nx + ix];
        return {ix0, ix1, iy0, iy1};
    }

    // The board copper does not change during a run, so how many shapes cover each cell is
    // counted once per halo and net clearance.
    const StaticCover& static_cover(const json& net, double halo) const {
        const std::pair<long, long> key{std::lround(halo * 1e6),
                                        std::lround(clearance_of_net(net) * 1e6)};
        const auto it = static_covers.find(key);
        if (it != static_covers.end()) return it->second;
        StaticCover sc;
        const size_t L = layers.size();
        sc.counts.assign(L + 1, std::vector<uint16_t>(cells(), 0));
        for (size_t li = 0; li < L; ++li) {
            for (const auto& s : static_by_layer[li]) count_shape(sc.counts[li], s, net, halo);
            for (int i = 0; i < cells(); ++i) sc.counts[L][i] += sc.counts[li][i];
        }
        // copper this wide keeps the edge clearance from the board edge
        const float edge_need =
            (float)(edge_clear + std::max(0.0, halo - clearance_of_net(net)) - 1e-6);
        for (auto& row : sc.counts) {
            std::vector<char> any(cells());
            for (int i = 0; i < cells(); ++i) {
                if (!outline_mask[i] || edge_dist[i] < edge_need)
                    row[i] = std::numeric_limits<uint16_t>::max();  // blocked for every net
                any[i] = row[i] > 0;
            }
            sc.any.push_back(std::move(any));
        }
        return static_covers.emplace(key, std::move(sc)).first->second;
    }

    // The cells of `layer` where copper of `net` has no room on the board: other nets' board
    // copper inflated by clearance + `halo`, and the outline. The number of layers as `layer`
    // means a via, which needs room on all of them. Only cells near the net's own pads
    // differ from the map every net shares.
    void board_blocked(const json& net, double halo, size_t layer, std::vector<char>& blocked) const {
        const StaticCover& sc = static_cover(net, halo);
        const bool via = layer == layers.size();
        blocked = sc.any[layer];
        own.resize(cells(), 0);
        std::vector<CellBox> boxes;
        const size_t first = via ? 0 : layer, last = via ? layers.size() : layer + 1;
        for (size_t li = first; li < last; ++li)
            for (const auto& s : static_by_layer[li])
                if (same_net(s.net, net)) boxes.push_back(count_shape(own, s, net, halo));
        const auto& counts = sc.counts[layer];
        for (const CellBox& b : boxes)
            for (int iy = b.iy0; iy <= b.iy1; ++iy)
                for (int ix = b.ix0; ix <= b.ix1; ++ix) {
                    const int i = idx(ix, iy);
                    if (own[i]) blocked[i] = counts[i] > own[i];
                }
        for (const CellBox& b : boxes)
            for (int iy = b.iy0; iy <= b.iy1; ++iy)
                for (int ix = b.ix0; ix <= b.ix1; ++ix) own[idx(ix, iy)] = 0;
        const double radius = std::max(0.0, halo - clearance_of_net(net));
        for (size_t li = first; li < last; ++li) mark_keepouts(blocked, li, radius, via);
    }

    // Block the cells where copper of this radius would reach into a rule area that does not
    // allow tracks (or vias).
    void mark_keepouts(std::vector<char>& blocked, size_t layer, double radius, bool via) const {
        for (const Keepout& area : keepouts) {
            if (!(via ? area.vias : area.tracks) || area.polygon.empty() ||
                !area.layers.count(layers[layer]))
                continue;
            double x0 = std::numeric_limits<double>::infinity(), y0 = x0, x1 = -x0, y1 = -x0;
            for (const auto& [x, y] : area.polygon) {
                x0 = std::min(x0, x);
                y0 = std::min(y0, y);
                x1 = std::max(x1, x);
                y1 = std::max(y1, y);
            }
            const int ix0 = std::max(0, (int)std::floor((x0 - radius - minx) / pitch));
            const int ix1 = std::min(nx - 1, (int)std::ceil((x1 + radius - minx) / pitch));
            const int iy0 = std::max(0, (int)std::floor((y0 - radius - miny) / pitch));
            const int iy1 = std::min(ny - 1, (int)std::ceil((y1 + radius - miny) / pitch));
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix) {
                    char& cell = blocked[idx(ix, iy)];
                    if (!cell && point_keepout_distance(cell_xy(ix, iy), area) <= radius) cell = 1;
                }
        }
    }

    // Whether a track of this half-width at `p` on `layer` stays out of every rule area that
    // does not allow tracks.
    bool clear_of_keepouts(const Point& p, const std::string& layer, double radius) const {
        for (const Keepout& area : keepouts)
            if (area.tracks && area.layers.count(layer) &&
                point_keepout_distance(p, area) <= radius)
                return false;
        return true;
    }
};

// ── routed copper ───────────────────────────────────────────────────────────────
struct NetCopper {
    std::vector<json> tracks, vias;
    std::vector<Shape> shapes;  // the same copper, for clearance math
    std::vector<uint32_t> on;   // per shape, the copper layers it is on (bit = layer index)
    std::vector<int> cells;     // grid nodes the copper's centreline runs through
    // Grid nodes within a distance of the first `shapes` shapes, each once. Every other net
    // asks for these again and again; see Ctx::covered().
    struct Cover {
        size_t shapes = 0;
        std::vector<int> nodes;
    };
    mutable std::map<double, Cover> cover;  // by distance
};

struct Registry {
    int n_cu = 2;
    std::vector<std::string> layers;  // copper layer names, top to bottom
    // Sorted by net name. A registry is saved and put back for every try, so the copies share
    // the nets' copper, and add() gives a shared net its own first.
    std::map<std::string, std::shared_ptr<NetCopper>> nets;
    std::map<std::string, int> ripup_count;

    void add(const std::string& net, const std::vector<json>& t, const std::vector<json>& v,
             const std::vector<int>& cells = {}) {
        std::shared_ptr<NetCopper>& held = nets[net];
        if (!held)
            held = std::make_shared<NetCopper>();
        else if (held.use_count() > 1)
            held = std::make_shared<NetCopper>(*held);
        NetCopper& c = *held;
        for (const auto& tr : t) {
            c.tracks.push_back(tr);
            Shape sh;
            if (track_shape_of(tr, sh)) add_shape(c, std::move(sh));
        }
        for (const auto& vi : v) {
            c.vias.push_back(vi);
            Shape sh;
            via_shape_of(vi, n_cu, sh);
            add_shape(c, std::move(sh));
        }
        c.cells.insert(c.cells.end(), cells.begin(), cells.end());
    }
    void add_shape(NetCopper& c, Shape sh) {
        uint32_t on = 0;
        for (size_t li = 0; li < layers.size(); ++li)
            if (sh.layers.count(layers[li])) on |= 1u << li;
        c.on.push_back(on);
        c.shapes.push_back(std::move(sh));
    }
    void set_tracks(const std::string& net, const std::vector<json>& t) {
        const std::shared_ptr<NetCopper> old = std::move(nets[net]);
        if (old)
            add(net, t, old->vias, old->cells);
        else
            add(net, t, {});
    }
    const std::vector<json>& tracks_of(const std::string& net) const {
        static const std::vector<json> empty;
        auto it = nets.find(net);
        return it == nets.end() ? empty : it->second->tracks;
    }
    void pop(const std::string& net) {
        nets.erase(net);
        ripup_count[net] += 1;
    }
    std::vector<json> all_tracks() const {
        std::vector<json> out;
        for (const auto& [net, c] : nets) out.insert(out.end(), c->tracks.begin(), c->tracks.end());
        return out;
    }
    std::vector<json> all_vias() const {
        std::vector<json> out;
        for (const auto& [net, c] : nets) out.insert(out.end(), c->vias.begin(), c->vias.end());
        return out;
    }
};

// ── time budget ─────────────────────────────────────────────────────────────────
struct Deadline {
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point at = std::chrono::steady_clock::time_point::max();
    bool hit = false;
    void set(double seconds) {
        if (seconds > 0)
            at = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                             std::chrono::duration<double>(seconds));
    }
    bool expired() {
        if (!hit && std::chrono::steady_clock::now() >= at) hit = true;
        return hit;
    }
    double elapsed() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }
};

// ── A* over the layered cell graph ──────────────────────────────────────────────
// The open list, ordered by lowest f, then deepest g, then lowest node. Neither cost is ever
// negative, so their bit patterns sort like the numbers and one integer holds both. Only the
// entries of the lowest cost band are kept in a heap; the rest wait unsorted in their band, and
// many are never looked at again.
class OpenList {
public:
    void clear() {
        heap_.clear();
        for (; band_ < used_; ++band_) bands_[band_].clear();
        band_ = used_ = 0;
    }
    void push(float f, float g, int node) {
        const Entry e{(uint64_t)bits(f) << 32 | (uint32_t)~bits(g), node};
        const size_t band = f < (float)MAX_BANDS / PER_UNIT ? (size_t)(f * PER_UNIT) : MAX_BANDS;
        if (band < band_) {
            heap_.push_back(e);
            std::push_heap(heap_.begin(), heap_.end(), after);
            return;
        }
        if (band >= bands_.size()) bands_.resize(band + 1);
        used_ = std::max(used_, band + 1);
        bands_[band].push_back(e);
    }
    bool pop(float& g, int& node) {
        while (heap_.empty()) {
            if (band_ >= used_) return false;
            heap_.swap(bands_[band_++]);  // every band before is empty: this one comes next
            std::make_heap(heap_.begin(), heap_.end(), after);
        }
        std::pop_heap(heap_.begin(), heap_.end(), after);
        const uint32_t gb = ~(uint32_t)heap_.back().key;
        std::memcpy(&g, &gb, sizeof g);
        node = heap_.back().node;
        heap_.pop_back();
        return true;
    }

private:
    static constexpr int PER_UNIT = 4;            // bands per unit of cost, one grid step
    static constexpr size_t MAX_BANDS = 1 << 16;  // the last one takes every cost above
    struct Entry {
        uint64_t key;
        int node;
    };
    static bool after(const Entry& a, const Entry& b) {
        return a.key != b.key ? a.key > b.key : a.node > b.node;
    }
    static uint32_t bits(float v) {
        uint32_t b;
        std::memcpy(&b, &v, sizeof b);
        return b;
    }
    std::vector<Entry> heap_;                // the entries of the bands before band_
    std::vector<std::vector<Entry>> bands_;  // by cost
    size_t band_ = 0, used_ = 0;             // the next band to take; one past the last in use
};

// Per-node state reused across searches; an epoch stamp marks the nodes a search has
// touched, so nothing is cleared between searches.
struct AStar {
    struct Node {
        float g = 0.f;
        int prev = -1;
        uint32_t seen = 0;
        signed char dir = -1;  // move index 0..3 that entered the node, -1 for via/start
    };
    std::vector<Node> nodes;
    std::vector<uint32_t> goal;
    std::vector<int> goals;  // the nodes stamped in `goal`
    uint32_t epoch = 0, goal_epoch = 0;
    OpenList open;

    void ensure(size_t n) {
        if (nodes.size() == n) return;
        nodes.assign(n, Node{});
        goal.assign(n, 0);
        goals.clear();
        epoch = goal_epoch = 0;
    }
    void new_goals() {
        goals.clear();
        if (++goal_epoch == 0) {
            std::fill(goal.begin(), goal.end(), 0);
            goal_epoch = 1;
        }
    }
    void add_goal(int n) {
        goal[n] = goal_epoch;
        goals.push_back(n);
    }
    bool is_goal(int n) const { return goal[n] == goal_epoch; }
};

// The connected regions of the free nodes, whatever a way through them costs. A search that
// starts in another region than its goals cannot succeed, but would only find out after
// visiting everything it can reach. Built when a search first asks. Vias blocked after that
// can only split a region further, so "not connected" stays true.
class Regions {
public:
    bool connected(const Grid& grid, const Layers& blocked, const std::vector<char>* via_blocked,
                   const std::vector<int>& from, const std::vector<int>& to) {
        if (row_.empty()) build(grid, blocked, via_blocked);
        std::set<int> roots;
        for (int node : from)
            if (const int run = run_at(grid, node); run >= 0) roots.insert(find(run));
        for (int node : to)
            if (const int run = run_at(grid, node); run >= 0 && roots.count(find(run))) return true;
        return false;
    }
    void clear() {
        row_.clear();
        runs_.clear();
        parent_.clear();
    }

private:
    struct Run {
        int from, to;  // columns, `to` not included
    };

    void build(const Grid& grid, const Layers& blocked, const std::vector<char>* via_blocked) {
        const int L = grid.n_layers(), nx = grid.nx, ny = grid.ny;
        // the runs of free cells along each row, joined to the runs they touch in the row before
        row_.reserve((size_t)L * ny + 1);
        for (int l = 0; l < L; ++l)
            for (int iy = 0; iy < ny; ++iy) {
                const size_t first = runs_.size();
                row_.push_back(first);
                const char* row = blocked[l].data() + (size_t)iy * nx;
                for (int x = 0; x < nx;) {
                    const void* start = std::memchr(row + x, 0, nx - x);
                    if (!start) break;
                    const int from = (int)((const char*)start - row);
                    const void* end = std::memchr(row + from, 1, nx - from);
                    x = end ? (int)((const char*)end - row) : nx;
                    parent_.push_back((int)runs_.size());
                    runs_.push_back({from, x});
                }
                if (iy > 0)
                    each_overlap(row_[row_.size() - 2], first, first, runs_.size(),
                                 [&](int a, int b, int, int) { join(a, b); });
            }
        row_.push_back(runs_.size());
        // and to the runs on the other layers a via reaches
        for (int iy = 0; iy < ny; ++iy)
            for (int l = 0; l < L; ++l)
                for (int k = l + 1; k < L; ++k) {
                    const size_t p = (size_t)l * ny + iy, q = (size_t)k * ny + iy;
                    each_overlap(row_[p], row_[p + 1], row_[q], row_[q + 1],
                                 [&](int a, int b, int from, int to) {
                                     if (find(a) == find(b)) return;
                                     if (!via_blocked ||
                                         std::memchr(via_blocked->data() + (size_t)iy * nx + from, 0,
                                                     to - from))
                                         join(a, b);
                                 });
                }
    }
    // Calls fn(a, b, from, to) for the runs a of one row and b of another that share columns.
    template <class Fn>
    void each_overlap(size_t a, size_t a_end, size_t b, size_t b_end, Fn&& fn) {
        while (a < a_end && b < b_end) {
            const int from = std::max(runs_[a].from, runs_[b].from);
            const int to = std::min(runs_[a].to, runs_[b].to);
            if (from < to) fn((int)a, (int)b, from, to);
            if (runs_[a].to < runs_[b].to)
                ++a;
            else
                ++b;
        }
    }
    // The run a node lies in, -1 where blocked.
    int run_at(const Grid& grid, int node) const {
        const int x = node % grid.nx;
        const size_t row = node / grid.nx;
        const auto begin = runs_.begin() + row_[row], end = runs_.begin() + row_[row + 1];
        const auto it = std::upper_bound(begin, end, x, [](int v, const Run& r) { return v < r.to; });
        return it != end && it->from <= x ? (int)(it - runs_.begin()) : -1;
    }
    int find(int i) {
        while (parent_[i] != i) i = parent_[i] = parent_[parent_[i]];
        return i;
    }
    void join(int a, int b) {
        a = find(a);
        b = find(b);
        parent_[std::max(a, b)] = std::min(a, b);
    }
    std::vector<Run> runs_;    // row by row, layer by layer
    std::vector<size_t> row_;  // where each row's runs start
    std::vector<int> parent_;  // by run
};

struct SearchSpec {
    const Layers* blocked = nullptr;
    const std::vector<char>* via_blocked = nullptr;  // per cell, for a via through every layer
    Regions* regions = nullptr;  // of these two maps
    const std::vector<float>* soft = nullptr;  // extra cost of entering a node (congestion)
    const std::vector<float>* via_soft = nullptr;  // the same for a via, per cell
    double via_cost = VIA_COST;
    double bend_cost = BEND_COST;
    // another net's pour on an inner signal layer: entering one of its cells costs pour_cost
    const std::vector<std::vector<short>>* pour_owner = nullptr;
    int pour_self = -1;
    float pour_cost = 0.f;
    // a via keeps this far (in cells, centre to centre) from the path's previous via: two
    // drills closer than the hole-to-hole gap are a DRC error, and the route is taken out
    double via_gap_cells = 0.0;
    // heuristic target: the goal nodes' bounding box and layers
    int gx0 = 0, gy0 = 0, gx1 = 0, gy1 = 0;
    unsigned goal_layers = 0;
    bool use_heuristic = true;
};

bool astar(const Grid& grid, AStar& st, const SearchSpec& sp, const std::vector<int>& starts,
           Deadline& dl, std::vector<int>& out_path) {
    const int N = grid.cells();
    const int L = grid.n_layers();
    st.ensure((size_t)N * L);
    if (++st.epoch == 0) {  // wrapped: clear the stamps
        for (AStar::Node& n : st.nodes) n.seen = 0;
        st.epoch = 1;
    }
    const float bend_cost = (float)sp.bend_cost, via_cost = (float)sp.via_cost;
    const auto h = [&](int layer, int ix, int iy) -> float {
        if (!sp.use_heuristic) return 0.f;
        const int dx = std::max({0, sp.gx0 - ix, ix - sp.gx1});
        const int dy = std::max({0, sp.gy0 - iy, iy - sp.gy1});
        float v = (float)(dx + dy);
        if (!(sp.goal_layers & (1u << layer))) v += via_cost;
        return v;
    };
    OpenList& open = st.open;
    open.clear();
    const auto reach = [&](int from, int to, int dir, float g, int layer, int ix, int iy) {
        AStar::Node& n = st.nodes[to];
        if (n.seen == st.epoch && !(g < n.g)) return;
        n = {g, from, st.epoch, (signed char)dir};
        open.push(g + h(layer, ix, iy), g, to);
    };
    for (int s : starts) {
        const int c = s % N;
        if ((*sp.blocked)[s / N][c] || st.nodes[s].seen == st.epoch) continue;
        reach(-1, s, -1, 0.f, s / N, c % grid.nx, c / grid.nx);
    }
    static const int moves[4][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}};
    long pops = 0;
    float g;
    int node;
    while (open.pop(g, node)) {
        if (g > st.nodes[node].g) continue;
        if ((++pops & 2047) == 0 && dl.expired()) return false;
        if (pops == 2048 && sp.regions &&
            !sp.regions->connected(grid, *sp.blocked, sp.via_blocked, starts, st.goals))
            return false;
        if (st.is_goal(node)) {
            out_path.clear();
            for (int n = node; n >= 0; n = st.nodes[n].prev) out_path.push_back(n);
            std::reverse(out_path.begin(), out_path.end());
            return true;
        }
        const int layer = node / N, cell = node - layer * N;
        const int iy = cell / grid.nx, ix = cell - iy * grid.nx;
        const int pd = st.nodes[node].dir;
        const std::vector<char>& blocked = (*sp.blocked)[layer];
        const short* owner = sp.pour_owner && !(*sp.pour_owner)[layer].empty()
                                 ? (*sp.pour_owner)[layer].data()
                                 : nullptr;
        for (int mi = 0; mi < 4; ++mi) {
            if (pd >= 0 && mi == (pd ^ 1)) continue;  // straight back: always dearer
            const int dx = moves[mi][0], dy = moves[mi][1];
            const int nx_ = ix + dx, ny_ = iy + dy;
            if (nx_ < 0 || ny_ < 0 || nx_ >= grid.nx || ny_ >= grid.ny) continue;
            const int ncell = ny_ * grid.nx + nx_;
            if (blocked[ncell]) continue;
            float step = 1.f;
            if (pd >= 0 && pd != mi) step += bend_cost;
            const int nb = layer * N + ncell;
            if (layer == 0 && dy != 0)
                step += (float)HV_BIAS;
            else if (layer == L - 1 && dx != 0)
                step += (float)HV_BIAS;
            if (sp.soft) step += (*sp.soft)[nb];
            if (owner && owner[ncell] != -1 && owner[ncell] != sp.pour_self) step += sp.pour_cost;
            reach(node, nb, mi, g + step, layer, nx_, ny_);
        }
        // A through-via occupies the cell on every copper layer and is wider than a track,
        // so it needs the via-halo map clear on ALL layers.
        bool via_ok = L > 1 && !(sp.via_blocked && (*sp.via_blocked)[cell]);
        if (via_ok && sp.via_gap_cells > 0) {
            // walk back to the path's last via, as far as the gap reaches
            const int back = (int)std::ceil(sp.via_gap_cells);
            int n = node;
            for (int k = 0; k <= back && n >= 0 && st.nodes[n].prev >= 0;
                 ++k, n = st.nodes[n].prev) {
                if (st.nodes[n].dir != -1) continue;
                const int c = n % N;
                const double dx = c % grid.nx - ix, dy = c / grid.nx - iy;
                if (dx * dx + dy * dy < sp.via_gap_cells * sp.via_gap_cells) via_ok = false;
                break;
            }
        }
        if (!via_ok) continue;
        const float ng = g + via_cost + (sp.via_soft ? (*sp.via_soft)[cell] : 0.f);
        for (int nl = 0; nl < L; ++nl)
            if (nl != layer && !(*sp.blocked)[nl][cell])
                reach(node, nl * N + cell, -1, ng, nl, ix, iy);
    }
    return false;
}

int sign(double v) { return (v > 1e-9) - (v < -1e-9); }

json mk_track(const std::string& tid, const Point& p1, const Point& p2, const json& net,
              double width, const std::string& layer) {
    return json{{"id", tid},
                {"net", net},
                {"layer", layer},
                {"width", width},
                {"kind", "segment"},
                {"p1", json::array({p1.first, p1.second})},
                {"p2", json::array({p2.first, p2.second})}};
}

// Emit merged colinear segment tracks for a run of points.
void emit_run(const std::vector<Point>& raw, const std::string& layer, const json& net,
              double width, std::vector<json>& tracks, IdCounter& tcnt) {
    std::vector<Point> pts;
    for (const auto& p : raw)
        if (pts.empty() || dist(pts.back(), p) > 1e-9) pts.push_back(p);
    if (pts.size() < 2) return;
    Point seg_start = pts[0];
    Point prev = pts[0];
    bool have_dir = false;
    std::pair<int, int> cur_dir{0, 0};
    for (size_t i = 1; i < pts.size(); ++i) {
        const Point& p = pts[i];
        std::pair<int, int> d{sign(p.first - prev.first), sign(p.second - prev.second)};
        if (!have_dir) {
            cur_dir = d;
            have_dir = true;
        } else if (d != cur_dir) {
            tracks.push_back(mk_track(tcnt.next(), seg_start, prev, net, width, layer));
            seg_start = prev;
            cur_dir = d;
        }
        prev = p;
    }
    if (seg_start != prev)
        tracks.push_back(mk_track(tcnt.next(), seg_start, prev, net, width, layer));
}

struct Geometry {
    std::vector<json> tracks, vias;
    std::vector<int> cells;
};

// Compress a node path into tracks + vias. `head` / `tail` are the stub points from the pad
// the path leaves to its first cell and from its last cell to the pad it lands on.
Geometry path_to_geometry(const Grid& grid, const std::vector<int>& path, const json& net,
                          double width, IdCounter& tcnt, IdCounter& vcnt, double via_dia,
                          double via_drill, const std::vector<Point>& head,
                          const std::vector<Point>& tail, double head_w = 0.0,
                          double tail_w = 0.0) {
    Geometry out;
    out.cells = path;
    const int N = grid.cells();
    const int n = (int)path.size();
    int i = 0;
    while (i < n) {
        const int layer = path[i] / N;
        int j = i + 1;
        while (j < n && path[j] / N == layer) ++j;
        std::vector<Point> pts;
        // a necked-down stub (head_w / tail_w) is a run of its own at its narrower width
        if (i == 0 && head_w > 0.0 && !head.empty()) {
            std::vector<Point> stub = head;
            stub.push_back(grid.node_xy(path[0]));
            emit_run(stub, grid.layers[layer], net, head_w, out.tracks, tcnt);
        } else if (i == 0) {
            pts.insert(pts.end(), head.begin(), head.end());
        }
        for (int k = i; k < j; ++k) pts.push_back(grid.node_xy(path[k]));
        if (j >= n && tail_w > 0.0 && !tail.empty()) {
            std::vector<Point> stub{grid.node_xy(path[n - 1])};
            stub.insert(stub.end(), tail.begin(), tail.end());
            emit_run(stub, grid.layers[layer], net, tail_w, out.tracks, tcnt);
        } else if (j >= n) {
            pts.insert(pts.end(), tail.begin(), tail.end());
        }
        emit_run(pts, grid.layers[layer], net, width, out.tracks, tcnt);
        if (j < n) {
            const Point v = grid.node_xy(path[j]);
            out.vias.push_back(json{{"id", vcnt.next()},
                                    {"net", net},
                                    {"at", json::array({v.first, v.second})},
                                    {"drill", via_drill},
                                    {"diameter", via_dia},
                                    {"layers", json::array({grid.layers.front(), grid.layers.back()})},
                                    {"type", "through"}});
        }
        i = j;
    }
    return out;
}

// The same-net board copper at `at` on each layer (the pad or via a route ends on).
std::vector<const Shape*> terminal_shapes(const Grid& grid, const Point& at, const json& net) {
    std::vector<const Shape*> out(grid.layers.size(), nullptr);
    for (size_t li = 0; li < grid.layers.size(); ++li)
        for (const auto& s : grid.static_by_layer[li])
            if (same_net(s.net, net) && shape_dist(s, at) <= 1e-9) {
                out[li] = &s;
                break;
            }
    return out;
}

// Another net's copper near a pad, and the room a stub's centreline must leave it.
struct Obstacle {
    const Shape* shape;
    double need, x0, y0, x1, y1;  // the shape's bounding box
};

Obstacle obstacle_of(const Grid& grid, const Shape& s, const json& net, double halo) {
    Obstacle o{&s, halo + grid.extra_clearance(net, s.net), 0, 0, 0, 0};
    shape_bbox(s, o.x0, o.y0, o.x1, o.y1);
    return o;
}

// Whether the straight centreline a->b keeps its distance from every shape in `near`.
bool segment_clear(const std::vector<Obstacle>& near, const Point& a, const Point& b) {
    const double x0 = std::min(a.first, b.first), x1 = std::max(a.first, b.first);
    const double y0 = std::min(a.second, b.second), y1 = std::max(a.second, b.second);
    for (const Obstacle& o : near) {
        if (o.x0 > x1 + o.need || o.x1 < x0 - o.need || o.y0 > y1 + o.need || o.y1 < y0 - o.need)
            continue;
        if (segment_shape_dist(*o.shape, a, b) < o.need - 1e-9) return false;
    }
    return true;
}

// Start / goal nodes of a route ending on the pad or via at `at`. Every free cell on the
// terminal's own copper is one. Failing that, the nearest free cells a stub from `at` reaches
// with clearance: straight, or with one bend, so a fine-pitch pad is left along its own axis
// past its neighbours before the stub turns onto the grid. `corner` keeps each bent stub's
// bend point. `obstacles` adds routed copper of other nets per layer.
struct Terminals {
    std::vector<int> nodes;
    std::map<int, Point> corner;
    double neck = 0.0;  // the stubs' narrower width when they neck down (#433), else 0
    bool has(int node) const { return std::find(nodes.begin(), nodes.end(), node) != nodes.end(); }
};

constexpr int MAX_STUBS_PER_LAYER = 6;
constexpr int MAX_STUB_CHECKS = 160;

Terminals terminal_nodes(const Grid& grid, const Layers& blocked, const Point& at,
                         const json& net, double halo, double width,
                         const std::vector<std::vector<const Shape*>>* obstacles = nullptr,
                         double stub_halo = -1.0, bool loose_stubs = false) {
    // `stub_halo` is the clearance a stub keeps when it is narrower than the route (a
    // neckdown); the cells it may end on still keep `halo`. `loose_stubs` (priced routing)
    // leaves a stub no wider than its pad unchecked.
    const double sh = stub_halo < 0.0 ? halo : stub_halo;
    Terminals out;
    const auto shapes = terminal_shapes(grid, at, net);
    bool any_shape = false;
    for (auto* s : shapes) any_shape = any_shape || s;
    for (int li = 0; li < grid.n_layers(); ++li) {
        const Shape* pad = shapes[li];
        if (any_shape && !pad) continue;
        double px0 = at.first, py0 = at.second, px1 = at.first, py1 = at.second;
        if (pad) shape_bbox(*pad, px0, py0, px1, py1);
        const double reach = std::max({px1 - at.first, at.first - px0, py1 - at.second,
                                       at.second - py0}) + halo + 2.0 * grid.pitch;
        // the copper a stub could come near
        const double m = reach + halo + 1.0;
        std::vector<Obstacle> near;
        auto consider = [&](const Shape& s) {
            double sx0, sy0, sx1, sy1;
            shape_bbox(s, sx0, sy0, sx1, sy1);
            if (sx0 > at.first + m || sx1 < at.first - m || sy0 > at.second + m ||
                sy1 < at.second - m)
                return;
            if (!same_net(s.net, net)) near.push_back(obstacle_of(grid, s, net, sh));
        };
        for (const auto& s : grid.static_by_layer[li]) consider(s);
        if (obstacles)
            for (const Shape* s : (*obstacles)[li]) consider(*s);
        bool found = false;
        if (pad) {
            const int ix0 = std::max(0, (int)std::ceil((px0 - grid.minx) / grid.pitch - 1e-9));
            const int ix1 = std::min(grid.nx - 1, (int)std::floor((px1 - grid.minx) / grid.pitch + 1e-9));
            const int iy0 = std::max(0, (int)std::ceil((py0 - grid.miny) / grid.pitch - 1e-9));
            const int iy1 = std::min(grid.ny - 1, (int)std::floor((py1 - grid.miny) / grid.pitch + 1e-9));
            // A cell on the pad is joined to the pad's centre by a stub of the route's width,
            // and a wide track's end there can reach past the pad: the stub keeps clearance
            // too, not only the cell (#436: a 2.5 mm stub from a 1 mm pad's centre overlapped
            // its neighbours by 0.35 mm).
            // Only the part of a stub that leaves the pad can come near other copper: a piece
            // whose ends both lie half the stub's width inside the pad's edge stays on it (pads
            // are convex); every other piece keeps the clearance. A stub no wider than the pad
            // is no exception: to a cell near the edge its own edge reaches past the pad (#439:
            // a 0.2 mm stitch stub came 0.147 mm from another net's via 0.15 mm off the pad).
            const bool wider = width > std::min(px1 - px0, py1 - py0) + 1e-9;
            const double r = width / 2.0 / std::cos(M_PI / 8.0);
            auto deep = [&](const Point& c) {
                for (int k = 0; k < 8; ++k) {
                    const double a = k * M_PI / 4.0;
                    if (shape_dist(*pad, {c.first + r * std::cos(a), c.second + r * std::sin(a)}) > 1e-9)
                        return false;
                }
                return true;
            };
            auto stub_ok = [&](const Point& from, const Point& c) {
                if (segment_clear(near, from, c)) return true;
                const int n = std::max(1, (int)std::ceil(dist(from, c) / 0.02));
                Point q = from;
                bool q_deep = deep(q);
                for (int k = 1; k <= n; ++k) {
                    const Point p{from.first + (c.first - from.first) * k / n,
                                  from.second + (c.second - from.second) * k / n};
                    const bool p_deep = deep(p);
                    if (!(q_deep && p_deep) && !segment_clear(near, q, p)) return false;
                    q = p;
                    q_deep = p_deep;
                }
                return true;
            };
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix) {
                    const Point c = grid.cell_xy(ix, iy);
                    if (blocked[li][grid.idx(ix, iy)] || shape_dist(*pad, c) > 1e-9) continue;
                    const int node = grid.node(li, ix, iy);
                    // priced (negotiated) routing may cross other nets' copper anyway; its
                    // result is made legal by a strict reroute, which checks the stub
                    bool ok = loose_stubs && !wider ? true : stub_ok(at, c);
                    // a straight stub that leaves the pad may still fit as two legs along it
                    for (const Point& bend : {Point{at.first, c.second}, Point{c.first, at.second}}) {
                        if (ok) break;
                        if (stub_ok(at, bend) && stub_ok(bend, c)) {
                            out.corner[node] = bend;
                            ok = true;
                        }
                    }
                    if (ok) {
                        out.nodes.push_back(node);
                        found = true;
                    }
                }
        }
        if (found) continue;
        // stub candidates: free cells out to the pad's extent plus a clearance and two cells
        const int rr = std::min(12, (int)std::ceil(reach / grid.pitch));
        const auto [cx, cy] = grid.nearest_cell(at);
        std::vector<std::pair<double, int>> cands;
        for (int dy = -rr; dy <= rr; ++dy)
            for (int dx = -rr; dx <= rr; ++dx) {
                const int ix = cx + dx, iy = cy + dy;
                if (ix < 0 || iy < 0 || ix >= grid.nx || iy >= grid.ny) continue;
                if (blocked[li][grid.idx(ix, iy)]) continue;
                // a stub only leaves the pad: it ends just past the pad's clearance
                const Point c = grid.cell_xy(ix, iy);
                if (pad ? shape_dist(*pad, c) > halo + 1.5 * grid.pitch
                        : dist(c, at) > 2.5 * grid.pitch)
                    continue;
                cands.push_back({dist(c, at), grid.idx(ix, iy)});
            }
        std::sort(cands.begin(), cands.end());
        int taken = 0, checks = 0;
        for (const auto& [d, cell] : cands) {
            if (taken >= MAX_STUBS_PER_LAYER || checks >= MAX_STUB_CHECKS) break;
            ++checks;
            const Point c = grid.cell_xy(cell % grid.nx, cell / grid.nx);
            const int node = li * grid.cells() + cell;
            if (segment_clear(near, at, c)) {
                out.nodes.push_back(node);
                ++taken;
                continue;
            }
            for (const Point& bend : {Point{at.first, c.second}, Point{c.first, at.second}}) {
                if (segment_clear(near, at, bend) &&
                    segment_clear(near, bend, c)) {
                    out.nodes.push_back(node);
                    out.corner[node] = bend;
                    ++taken;
                    break;
                }
            }
        }
    }
    return out;
}

// ── airwires ────────────────────────────────────────────────────────────────────
struct Air {
    std::string net;
    Point p1, p2;
    double len() const { return dist(p1, p2); }
};

Air air_of(const json& a) {
    return Air{a["net"].get<std::string>(),
               {getf(a["p1"][0]), getf(a["p1"][1])},
               {getf(a["p2"][0]), getf(a["p2"][1])}};
}

bool air_less(const Air& a, const Air& b) {
    const double la = a.len(), lb = b.len();
    if (la != lb) return la < lb;
    if (a.net != b.net) return a.net < b.net;
    if (a.p1 != b.p1) return a.p1 < b.p1;
    return a.p2 < b.p2;
}

enum class Fail { none, no_terminal, blocked, congested, time_budget };

const char* fail_code(Fail f) {
    switch (f) {
        case Fail::no_terminal:
            return "pad_unreachable";
        case Fail::blocked:
            return "blocked";
        case Fail::time_budget:
            return "time_budget";
        default:
            return "congested";
    }
}

const char* fail_reason(Fail f) {
    switch (f) {
        case Fail::no_terminal:
            return "a pad cannot be left without breaking clearance to its neighbours, even "
                   "with the track necked down to the board's minimum width: try a finer "
                   "pitch, a smaller net-class clearance, or move the neighbours";
        case Fail::blocked:
            return "no path even with no other net routed: parts, the outline or clearances wall "
                   "it in; move parts or give it room";
        case Fail::time_budget:
            return "the time budget ran out before this net was finished: raise time_budget_s";
        default:
            return "every path is taken by other nets' tracks: move parts apart, give the board "
                   "room, or allow more rip-up passes";
    }
}

// ── router context ──────────────────────────────────────────────────────────────
struct Ctx {
    const json& board;
    Rules& rules;
    Grid& grid;
    Registry reg;
    IdCounter tcnt, vcnt;
    double via_cost, bend_cost;
    Deadline dl;
    bool neckdown = true;    // a wide track may leave a fine-pitch pad narrower (#433)
    double neck_min = 0.15;  // the board's minimum track width
    AStar astar;
    std::vector<float> history;  // negotiated-congestion history cost per node
    // Layers no signal track may use: a plane keeps only its own pour nets' copper.
    // Empty when every layer is a signal layer.
    std::vector<char> plane;
    std::vector<std::set<std::string>> plane_nets;
    // Inner signal layers that carry a pour (#439): per layer, which pour net's outline each
    // cell lies in (an index into pour_names; -1 none, -2 more than one net). Empty rows for
    // the other layers; empty when there is no such pour.
    std::vector<std::vector<short>> pour_owner;
    std::vector<std::string> pour_names;
    double pour_cost = DEFAULT_POUR_COST;

    Ctx(const json& b, Rules& r, Grid& g, double vc, double bc)
        : board(b), rules(r), grid(g), tcnt(b, "t", "tracks"), vcnt(b, "v", "vias"),
          via_cost(vc), bend_cost(bc) {
        reg.n_cu = n_cu_of(b);
        reg.layers = g.layers;
    }

    double halo(const std::string& net, double width) {
        return rules.of(net).clearance + width / 2.0;
    }

    // Blocked maps for a track of `net`: board copper always; routed copper of other nets
    // unless `soft_routed`, in which case it is priced by soft_costs() instead.
    void blocked_for(const std::string& net, double halo_v, bool soft_routed, Layers& out) {
        const json jn(net);
        const int N = grid.cells(), L = grid.n_layers();
        out.resize(L);
        for (int li = 0; li < L; ++li) {
            grid.board_blocked(jn, halo_v, li, out[li]);
            if (li < (int)plane.size() && plane[li] && !plane_nets[li].count(net))
                std::fill(out[li].begin(), out[li].end(), 1);
        }
        if (soft_routed) return;
        for (const auto& [other, c] : reg.nets) {
            if (other == net) continue;
            for (int node : covered(*c, halo_v + grid.extra_clearance(jn, json(other))))
                out[node / N][node % N] = 1;
        }
    }

    // The same for a via, per cell: no room on one layer or more. A via may cross a plane
    // (it gets an antipad there).
    void via_blocked_for(const std::string& net, double halo_v, bool soft_routed,
                         std::vector<char>& out) {
        const json jn(net);
        const int N = grid.cells();
        grid.board_blocked(jn, halo_v, grid.n_layers(), out);
        if (soft_routed) return;
        for (const auto& [other, c] : reg.nets) {
            if (other == net) continue;
            for (int node : covered(*c, halo_v + grid.extra_clearance(jn, json(other))))
                out[node % N] = 1;
        }
    }

    // The grid nodes closer than `halo` to a net's routed copper, each once. Copper is only
    // ever added to a NetCopper, so only the shapes added since the last call are measured.
    const std::vector<int>& covered(const NetCopper& c, double halo) {
        NetCopper::Cover& cover = c.cover[halo];
        if (cover.shapes == c.shapes.size()) return cover.nodes;
        const int N = grid.cells(), L = grid.n_layers();
        stamp.resize((size_t)N * L, 0);
        if (++stamp_id == 0) {  // wrapped: clear the stamps
            std::fill(stamp.begin(), stamp.end(), 0);
            stamp_id = 1;
        }
        for (int node : cover.nodes) stamp[node] = stamp_id;
        for (; cover.shapes < c.shapes.size(); ++cover.shapes) {
            const Shape& s = c.shapes[cover.shapes];
            double bx0, by0, bx1, by1;
            shape_bbox(s, bx0, by0, bx1, by1);
            const int ix0 = std::max(0, (int)std::floor((bx0 - halo - grid.minx) / grid.pitch));
            const int ix1 = std::min(grid.nx - 1, (int)std::ceil((bx1 + halo - grid.minx) / grid.pitch));
            const int iy0 = std::max(0, (int)std::floor((by0 - halo - grid.miny) / grid.pitch));
            const int iy1 = std::min(grid.ny - 1, (int)std::ceil((by1 + halo - grid.miny) / grid.pitch));
            for (int li = 0; li < L; ++li) {
                if (!(c.on[cover.shapes] >> li & 1u)) continue;
                for (int iy = iy0; iy <= iy1; ++iy)
                    for (int ix = ix0; ix <= ix1; ++ix) {
                        const int node = grid.node(li, ix, iy);
                        if (stamp[node] == stamp_id || !(shape_dist(s, grid.cell_xy(ix, iy)) < halo))
                            continue;
                        stamp[node] = stamp_id;
                        cover.nodes.push_back(node);
                    }
            }
        }
        return cover.nodes;
    }

    // Keep a new via of `net` a hole-to-hole gap from the net's own drills: its routed vias
    // and its plated pads that go through every layer.
    double hole_gap() const {
        if (board.contains("rules") && board["rules"].is_object() &&
            board["rules"].contains("hole_to_hole_min"))
            return getf(board["rules"]["hole_to_hole_min"], 0.25);
        return 0.25;
    }
    void mark_own_holes(const std::string& net, std::vector<char>& via_blocked) {
        const NetRule& rule = rules.of(net);
        const double h2h = hole_gap();
        std::vector<std::pair<Point, double>> holes;  // centre, keep-out radius
        auto it = reg.nets.find(net);
        if (it != reg.nets.end())
            for (const auto& v : it->second->vias)
                holes.push_back({{getf(v["at"][0]), getf(v["at"][1])},
                                 getf(v.value("drill", json(rule.via_drill))) / 2.0 + h2h +
                                     rule.via_drill / 2.0});
        const json jn(net);
        for (const auto& s : grid.static_by_layer.front()) {
            // the net's plated through pads: their copper edge stands in for the drill's
            if (!same_net(s.net, jn) || s.layers.size() < (size_t)grid.n_layers()) continue;
            const double r = h2h + rule.via_drill / 2.0;
            double x0, y0, x1, y1;
            shape_bbox(s, x0, y0, x1, y1);
            const int ix0 = std::max(0, (int)std::floor((x0 - r - grid.minx) / grid.pitch));
            const int ix1 = std::min(grid.nx - 1, (int)std::ceil((x1 + r - grid.minx) / grid.pitch));
            const int iy0 = std::max(0, (int)std::floor((y0 - r - grid.miny) / grid.pitch));
            const int iy1 = std::min(grid.ny - 1, (int)std::ceil((y1 + r - grid.miny) / grid.pitch));
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix)
                    if (shape_dist(s, grid.cell_xy(ix, iy)) < r)
                        via_blocked[grid.idx(ix, iy)] = 1;
        }
        for (const auto& [c, r] : holes) {
            const int ix0 = std::max(0, (int)std::floor((c.first - r - grid.minx) / grid.pitch));
            const int ix1 = std::min(grid.nx - 1, (int)std::ceil((c.first + r - grid.minx) / grid.pitch));
            const int iy0 = std::max(0, (int)std::floor((c.second - r - grid.miny) / grid.pitch));
            const int iy1 = std::min(grid.ny - 1, (int)std::ceil((c.second + r - grid.miny) / grid.pitch));
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix)
                    if (dist(grid.cell_xy(ix, iy), c) < r)
                        via_blocked[grid.idx(ix, iy)] = 1;
        }
    }

    // Other nets' routed copper per layer, for the stub checks.
    std::vector<std::vector<const Shape*>> routed_obstacles(const std::string& net) {
        std::vector<std::vector<const Shape*>> out(grid.n_layers());
        for (const auto& [other, c] : reg.nets) {
            if (other == net) continue;
            for (size_t i = 0; i < c->shapes.size(); ++i)
                for (int li = 0; li < grid.n_layers(); ++li)
                    if (c->on[i] >> li & 1u) out[li].push_back(&c->shapes[i]);
        }
        return out;
    }

    // Congestion price of each node for `net` with copper of half-width `halo_v` there:
    // `pres` per other net whose copper (inflated by the halo) covers it, plus the
    // accumulated history.
    void soft_costs(const std::string& net, double halo_v, double pres, std::vector<float>& soft) {
        if (history.empty())
            soft.assign((size_t)grid.cells() * grid.n_layers(), 0.f);
        else
            soft = history;
        const json jn(net);
        for (const auto& [other, c] : reg.nets)
            if (other != net)
                for (int node : covered(*c, halo_v + grid.extra_clearance(jn, json(other))))
                    soft[node] += (float)pres;
    }

    std::vector<uint32_t> stamp;  // scratch for covered()
    uint32_t stamp_id = 0;
};

// Stub points from the pad at `at` to the terminal node a path starts on, and back.
std::vector<Point> stub_head(const Terminals& t, int node, const Point& at) {
    if (!t.has(node)) return {};
    auto it = t.corner.find(node);
    if (it == t.corner.end()) return {at};
    return {at, it->second};
}

std::vector<Point> stub_tail(const Terminals& t, int node, const Point& at) {
    auto head = stub_head(t, node, at);
    std::reverse(head.begin(), head.end());
    return head;
}

struct RouteOpts {
    double width;
    bool soft = false;  // negotiated mode: other nets' copper is priced, not blocked
    double pres = 0.0;
};

// What one net routes against: other nets' copper blocked (strict) or priced (negotiated),
// for tracks of the working width and for vias. Other nets do not change while a net is
// routed, so this is built once per net, into the maps of the net before: they are large.
struct NetMaps {
    double halo = 0.0;
    Layers blocked;
    std::vector<char> via_blocked;     // per cell: no room for a via on some layer
    Regions regions;                    // of the two maps
    std::vector<float> soft, via_soft;  // per node; per cell, summed over the layers
    std::vector<float> via_layers;      // scratch: a via's price per node
    std::vector<std::vector<const Shape*>> obstacles;  // other nets' routed copper, per layer
};

void net_maps(Ctx& ctx, const std::string& net, const RouteOpts& ro, NetMaps& m) {
    const NetRule& rule = ctx.rules.of(net);
    m.halo = rule.clearance + ro.width / 2.0;
    const double via_halo = rule.clearance + rule.via_dia / 2.0;
    ctx.blocked_for(net, m.halo, ro.soft, m.blocked);
    ctx.via_blocked_for(net, via_halo, ro.soft, m.via_blocked);
    ctx.mark_own_holes(net, m.via_blocked);
    m.regions.clear();
    if (ro.soft) {
        const size_t N = ctx.grid.cells(), L = ctx.grid.n_layers();
        ctx.soft_costs(net, m.halo, ro.pres, m.soft);
        ctx.soft_costs(net, via_halo, ro.pres, m.via_layers);
        m.via_soft.assign(N, 0.f);
        for (size_t l = 0; l < L; ++l) {
            const float* from = m.via_layers.data() + l * N;
            float* to = m.via_soft.data();
            for (size_t c = 0; c < N; ++c) to[c] += from[c];
        }
    }
    m.obstacles = ctx.routed_obstacles(net);
}

// One connection of `net` from `a` (plus the extra start nodes) to `b` (plus the extra goal
// nodes). Fills `geom`; returns why it failed.
Fail connect(Ctx& ctx, const std::string& net, const Point& a, const Point& b,
             const std::vector<int>& extra_starts, const std::vector<int>& extra_goals,
             const RouteOpts& ro, NetMaps& m, Geometry& geom) {
    const NetRule& rule = ctx.rules.of(net);
    const json jn(net);
    const double halo = m.halo;
    const Layers& blocked = m.blocked;
    // Stubs keep clear of other nets' routed copper even when the route itself may cross it
    // at a price: a stub is never priced. Only a pad with no other way out ignores it.
    auto ends = [&](const Point& at) {
        Terminals t =
            terminal_nodes(ctx.grid, blocked, at, jn, halo, ro.width, &m.obstacles, -1.0, ro.soft);
        if (t.nodes.empty() && ro.soft)
            t = terminal_nodes(ctx.grid, blocked, at, jn, halo, ro.width, nullptr, -1.0, true);
        if (!t.nodes.empty() || !ctx.neckdown) return t;
        // As a person routing by hand does: leave the pad at the pad's own width, or at the
        // board's minimum, and widen to the route's width once clear of the neighbours.
        double pad_w = ro.width;
        for (const Shape* s : terminal_shapes(ctx.grid, at, jn))
            if (s) {
                double x0, y0, x1, y1;
                shape_bbox(*s, x0, y0, x1, y1);
                pad_w = std::min(pad_w, std::min(x1 - x0, y1 - y0));
                break;
            }
        for (double w : {std::max(ctx.neck_min, pad_w), ctx.neck_min}) {
            if (w >= ro.width - 1e-9) continue;
            t = terminal_nodes(ctx.grid, blocked, at, jn, halo, w, &m.obstacles,
                               rule.clearance + w / 2.0, ro.soft);
            if (!t.nodes.empty()) {
                t.neck = w;
                return t;
            }
        }
        return t;
    };
    const Terminals ta = ends(a);
    const Terminals tb = ends(b);
    std::vector<int> starts = ta.nodes, goals_v = tb.nodes;
    starts.insert(starts.end(), extra_starts.begin(), extra_starts.end());
    goals_v.insert(goals_v.end(), extra_goals.begin(), extra_goals.end());
    if (starts.empty() || goals_v.empty()) return Fail::no_terminal;

    const Grid& grid = ctx.grid;
    const int N = grid.cells();
    SearchSpec sp;
    sp.blocked = &blocked;
    sp.via_blocked = &m.via_blocked;
    sp.regions = &m.regions;
    sp.via_cost = ctx.via_cost;
    sp.bend_cost = ctx.bend_cost;
    sp.via_gap_cells = (rule.via_drill + ctx.hole_gap()) / ctx.grid.pitch;
    if (ro.soft) {
        sp.soft = &m.soft;
        sp.via_soft = &m.via_soft;
    }
    if (ctx.pour_cost > 0 && !ctx.pour_owner.empty()) {
        sp.pour_owner = &ctx.pour_owner;
        sp.pour_cost = (float)ctx.pour_cost;
        const auto it = std::find(ctx.pour_names.begin(), ctx.pour_names.end(), net);
        sp.pour_self = it == ctx.pour_names.end() ? -1 : (int)(it - ctx.pour_names.begin());
    }
    ctx.astar.ensure((size_t)N * grid.n_layers());
    ctx.astar.new_goals();
    sp.gx0 = sp.gy0 = std::numeric_limits<int>::max();
    sp.gx1 = sp.gy1 = std::numeric_limits<int>::min();
    for (int gnode : goals_v) {
        ctx.astar.add_goal(gnode);
        const int c = gnode % N;
        sp.gx0 = std::min(sp.gx0, c % grid.nx);
        sp.gx1 = std::max(sp.gx1, c % grid.nx);
        sp.gy0 = std::min(sp.gy0, c / grid.nx);
        sp.gy1 = std::max(sp.gy1, c / grid.nx);
        sp.goal_layers |= 1u << (gnode / N);
    }
    std::vector<int> path;
    if (!astar(grid, ctx.astar, sp, starts, ctx.dl, path))
        return ctx.dl.hit ? Fail::time_budget : Fail::blocked;
    geom = path_to_geometry(grid, path, jn, ro.width, ctx.tcnt, ctx.vcnt, rule.via_dia,
                            rule.via_drill, stub_head(ta, path.front(), a),
                            stub_tail(tb, path.back(), b), ta.neck, tb.neck);
    return Fail::none;
}

Fail connect(Ctx& ctx, const std::string& net, const Point& a, const Point& b,
             const RouteOpts& ro, Geometry& geom) {
    NetMaps m;
    net_maps(ctx, net, ro, m);
    return connect(ctx, net, a, b, {}, {}, ro, m, geom);
}

// Route the airwires of one net, shortest first, growing a tree: each connection may start
// from and land on copper the net already has. Returns the airwires left unconnected with
// the reason each failed.
std::vector<std::pair<Air, Fail>> route_net(Ctx& ctx, const std::string& net,
                                            std::vector<Air> airs, const RouteOpts& ro,
                                            NetMaps& maps) {
    std::sort(airs.begin(), airs.end(), air_less);
    // union-find over airwire endpoints; each component keeps the nodes its copper covers
    std::vector<Point> pts;
    auto key = [&](const Point& p) {
        for (size_t i = 0; i < pts.size(); ++i)
            if (dist(pts[i], p) <= 1e-6) return (int)i;
        pts.push_back(p);
        return (int)pts.size() - 1;
    };
    std::vector<std::pair<int, int>> ends;
    for (const auto& a : airs) {
        const int i = key(a.p1);
        const int j = key(a.p2);
        ends.push_back({i, j});
    }
    std::vector<int> parent(pts.size());
    std::vector<std::vector<int>> comp_cells(pts.size());
    for (size_t i = 0; i < pts.size(); ++i) parent[i] = (int)i;
    auto find = [&](int i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };

    std::vector<Fail> why(airs.size(), Fail::none);
    std::vector<char> done(airs.size(), 0);
    net_maps(ctx, net, ro, maps);
    for (int pass = 0; pass < 2; ++pass) {
        bool progress = false;
        for (size_t k = 0; k < airs.size(); ++k) {
            if (done[k]) continue;
            const int ca = find(ends[k].first), cb = find(ends[k].second);
            if (ca == cb) {
                done[k] = 1;
                continue;
            }
            if (ctx.dl.expired()) {
                why[k] = Fail::time_budget;
                continue;
            }
            Geometry geom;
            const Fail f = connect(ctx, net, airs[k].p1, airs[k].p2, comp_cells[ca],
                                   comp_cells[cb], ro, maps, geom);
            if (f != Fail::none) {
                why[k] = f;
                continue;
            }
            ctx.reg.add(net, geom.tracks, geom.vias, geom.cells);
            if (!geom.vias.empty()) ctx.mark_own_holes(net, maps.via_blocked);
            parent[cb] = ca;
            auto& cc = comp_cells[ca];
            cc.insert(cc.end(), comp_cells[cb].begin(), comp_cells[cb].end());
            cc.insert(cc.end(), geom.cells.begin(), geom.cells.end());
            comp_cells[cb].clear();
            done[k] = 1;
            progress = true;
        }
        if (!progress) break;
    }
    std::vector<std::pair<Air, Fail>> failed;
    for (size_t k = 0; k < airs.size(); ++k)
        if (!done[k] && find(ends[k].first) != find(ends[k].second))
            failed.push_back({airs[k], why[k]});
    return failed;
}

// Other nets whose routed copper comes closer to `net`'s than their clearance allows.
std::vector<std::string> conflicting_nets(Ctx& ctx, const std::string& net) {
    std::vector<std::string> out;
    auto it = ctx.reg.nets.find(net);
    if (it == ctx.reg.nets.end()) return out;
    const auto& mine = it->second->shapes;
    const double my_clr = ctx.rules.of(net).clearance;
    for (const auto& [other, c] : ctx.reg.nets) {
        if (other == net) continue;
        const double need = std::max(my_clr, ctx.rules.of(other).clearance) - 1e-6;
        bool hit = false;
        for (const auto& a : mine) {
            double ax0, ay0, ax1, ay1;
            shape_bbox(a, ax0, ay0, ax1, ay1);
            for (const auto& b : c->shapes) {
                double bx0, by0, bx1, by1;
                shape_bbox(b, bx0, by0, bx1, by1);
                if (bx0 > ax1 + need || bx1 < ax0 - need || by0 > ay1 + need || by1 < ay0 - need)
                    continue;
                bool common = false;
                for (const auto& l : a.layers)
                    if (b.layers.count(l)) {
                        common = true;
                        break;
                    }
                if (common && copper_gap(a, b) < need) {
                    hit = true;
                    break;
                }
            }
            if (hit) break;
        }
        if (hit) out.push_back(other);
    }
    return out;
}

// Route a net at its working width. A power net first tries the wider power width and keeps
// its class width when the wide track does not fit.
std::vector<std::pair<Air, Fail>> route_net_best(Ctx& ctx, const std::string& net,
                                                 const std::vector<Air>& airs, double power_width,
                                                 bool soft, double pres, NetMaps& maps) {
    const NetRule& rule = ctx.rules.of(net);
    if (rule.power && !rule.explicit_width && power_width > rule.width) {
        auto before = ctx.reg.nets.find(net);
        const bool had = before != ctx.reg.nets.end();
        const std::shared_ptr<NetCopper> saved = had ? before->second : nullptr;
        auto failed = route_net(ctx, net, airs, RouteOpts{power_width, soft, pres}, maps);
        if (failed.empty() || ctx.dl.hit) return failed;
        if (had)
            ctx.reg.nets[net] = saved;
        else
            ctx.reg.nets.erase(net);
    }
    return route_net(ctx, net, airs, RouteOpts{rule.width, soft, pres}, maps);
}

// ── differential pairs ──────────────────────────────────────────────────────────
const char* DIFF_SUF[][2] = {{"_P", "_N"}, {"_p", "_n"}, {"+", "-"},
                             {"_DP", "_DN"}, {"_DP", "_DM"}, {"DP", "DN"}, {"DP", "DM"}};

bool ends_with(const std::string& s, const std::string& suf) {
    return s.size() > suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0;
}

// returns {found, partner, is_positive}. With `have`, only a partner that exists counts.
std::tuple<bool, std::string, bool> diff_complement(const std::string& name,
                                                    const std::set<std::string>& have) {
    for (const auto& suf : DIFF_SUF) {
        const std::string pos = suf[0], neg = suf[1];
        if (ends_with(name, pos)) {
            std::string partner = name.substr(0, name.size() - pos.size()) + neg;
            if (have.empty() || have.count(partner)) return {true, partner, true};
        }
        if (ends_with(name, neg)) {
            std::string partner = name.substr(0, name.size() - neg.size()) + pos;
            if (have.empty() || have.count(partner)) return {true, partner, false};
        }
    }
    return {false, "", false};
}

std::vector<std::pair<std::string, std::string>> resolve_diff_pairs(
    const std::vector<Air>& airwires, const json& opts) {
    std::set<std::string> have;
    for (const auto& a : airwires) have.insert(a.net);
    std::vector<std::pair<std::string, std::string>> pairs;
    std::set<std::string> seen;

    if (opts.contains("diff_pairs") && opts["diff_pairs"].is_array() &&
        !opts["diff_pairs"].empty()) {
        for (const auto& entry : opts["diff_pairs"]) {
            if (!entry.is_array() || entry.size() < 2) continue;
            std::string a = entry[0].is_string() ? entry[0].get<std::string>() : entry[0].dump();
            std::string b = entry[1].is_string() ? entry[1].get<std::string>() : entry[1].dump();
            if (seen.count(a) || seen.count(b) || !have.count(a) || !have.count(b)) continue;
            auto [found, partner, is_pos] = diff_complement(a, {});
            if (found && !is_pos) std::swap(a, b);
            pairs.push_back({a, b});
            seen.insert(a);
            seen.insert(b);
        }
        return pairs;
    }
    if (opts.value("no_auto_diff", false)) return pairs;

    for (const auto& net : have) {
        if (seen.count(net)) continue;
        auto [found, partner, is_pos] = diff_complement(net, have);
        if (!found || seen.count(partner)) continue;
        std::pair<std::string, std::string> pair = is_pos ? std::make_pair(net, partner)
                                                          : std::make_pair(partner, net);
        pairs.push_back(pair);
        seen.insert(pair.first);
        seen.insert(pair.second);
    }
    return pairs;
}

// order a net's segment tracks into a single open polyline.
std::vector<Point> polyline_of(const std::vector<json>& tracks) {
    std::vector<std::pair<Point, Point>> segs;
    for (const auto& t : tracks) {
        if (t.value("kind", std::string("segment")) != "segment") continue;
        segs.push_back({{getf(t["p1"][0]), getf(t["p1"][1])}, {getf(t["p2"][0]), getf(t["p2"][1])}});
    }
    if (segs.empty()) return {};
    auto key = [](const Point& p) -> std::pair<double, double> {
        return {py_round_n(p.first, 4), py_round_n(p.second, 4)};
    };
    std::map<std::pair<double, double>, std::vector<std::pair<std::pair<double, double>, Point>>> adj;
    for (const auto& [a, b] : segs) {
        adj[key(a)].push_back({key(b), b});
        adj[key(b)].push_back({key(a), a});
    }
    std::vector<std::pair<double, double>> ends;
    for (const auto& [k, v] : adj)
        if (v.size() == 1) ends.push_back(k);
    if (ends.empty()) return {};
    std::pair<double, double> start = *std::min_element(ends.begin(), ends.end());
    bool found_start = false;
    Point start_xy{0, 0};
    for (const auto& [a, b] : segs) {
        if (key(a) == start) {
            start_xy = a;
            found_start = true;
            break;
        }
        if (key(b) == start) {
            start_xy = b;
            found_start = true;
            break;
        }
    }
    if (!found_start) return {};
    std::vector<Point> poly{start_xy};
    std::set<std::pair<std::pair<double, double>, std::pair<double, double>>> visited;
    std::pair<double, double> cur = start;
    int steps = 0;
    while (steps <= (int)segs.size() + 1) {
        steps += 1;
        bool have_next = false;
        std::pair<double, double> nk;
        Point nxy{0, 0};
        for (const auto& [k2, xy] : adj[cur]) {
            auto edge = std::minmax(cur, k2);
            std::pair<std::pair<double, double>, std::pair<double, double>> e{edge.first,
                                                                              edge.second};
            if (visited.count(e)) continue;
            nk = k2;
            nxy = xy;
            have_next = true;
            visited.insert(e);
            break;
        }
        if (!have_next) break;
        poly.push_back(nxy);
        cur = nk;
    }
    return poly;
}

double polyline_length(const std::vector<Point>& poly) {
    double s = 0.0;
    for (size_t i = 0; i + 1 < poly.size(); ++i) s += dist(poly[i], poly[i + 1]);
    return s;
}

std::vector<json> polyline_to_tracks(const std::vector<Point>& poly, const json& net,
                                     double width, const std::string& layer, IdCounter& tcnt) {
    std::vector<json> tracks;
    emit_run(poly, layer, net, width, tracks, tcnt);
    return tracks;
}

// True if `poly` keeps clearance from OTHER-net copper (board and routed) and stays inside
// the outline.
bool poly_clear_of_others(Ctx& ctx, const std::vector<Point>& poly, const std::string& layer,
                          const std::string& net, const std::string& partner) {
    const Grid& grid = ctx.grid;
    const json jn(net), jp(partner);
    const double halo = ctx.halo(net, ctx.rules.of(net).width);
    const int li = std::max(0, grid.layer_index(layer));
    std::vector<Obstacle> others;
    for (const auto& s : grid.static_by_layer[li])
        if (!same_net(s.net, jn) && !same_net(s.net, jp))
            others.push_back(obstacle_of(grid, s, jn, halo));
    for (const auto& [other, c] : ctx.reg.nets) {
        if (other == net || other == partner) continue;
        for (const auto& s : c->shapes)
            if (s.layers.count(layer)) others.push_back(obstacle_of(grid, s, jn, halo));
    }
    std::vector<Point> samples(poly);
    for (size_t i = 0; i + 1 < poly.size(); ++i)
        samples.push_back({(poly[i].first + poly[i + 1].first) / 2.0,
                           (poly[i].second + poly[i + 1].second) / 2.0});
    for (const auto& p : samples) {
        if (!grid.clear_of_keepouts(p, layer, halo - grid.clearance_of_net(jn))) return false;
        auto [ix, iy] = grid.nearest_cell(p);
        if (!grid.outline_mask[grid.idx(ix, iy)]) {
            if (!poly.empty() && p != poly.front() && p != poly.back()) return false;
        }
    }
    for (size_t i = 0; i + 1 < poly.size(); ++i)
        if (!segment_clear(others, poly[i], poly[i + 1])) return false;
    return true;
}

// build complement polyline by offsetting primary's dominant run. returns {ok, poly, side}.
std::tuple<bool, std::vector<Point>, int> couple_complement(const std::vector<Point>& poly_p,
                                                            const Air& air_n, double offset) {
    int best_i = -1;
    double best_len = 0.0;
    for (size_t i = 0; i + 1 < poly_p.size(); ++i) {
        double d = dist(poly_p[i], poly_p[i + 1]);
        if (d > best_len) {
            best_len = d;
            best_i = (int)i;
        }
    }
    if (best_i < 0 || best_len <= 1e-6) return {false, {}, 0};
    Point a = poly_p[best_i], b = poly_p[best_i + 1];
    double dx = b.first - a.first, dy = b.second - a.second;
    double ln = std::hypot(dx, dy);
    double lnx = -dy / ln, lny = dx / ln;
    Point np1 = air_n.p1, np2 = air_n.p2;
    Point mid{(a.first + b.first) / 2.0, (a.second + b.second) / 2.0};
    Point npmid{(np1.first + np2.first) / 2.0, (np1.second + np2.second) / 2.0};
    double dot = (npmid.first - mid.first) * lnx + (npmid.second - mid.second) * lny;
    int side = dot >= 0 ? 1 : -1;
    Point oa{a.first + side * offset * lnx, a.second + side * offset * lny};
    Point ob{b.first + side * offset * lnx, b.second + side * offset * lny};
    std::vector<Point> run;
    if (dist(np1, oa) + dist(np2, ob) <= dist(np1, ob) + dist(np2, oa))
        run = {np1, oa, ob, np2};
    else
        run = {np1, ob, oa, np2};
    std::vector<Point> poly{run[0]};
    for (size_t i = 1; i < run.size(); ++i)
        if (dist(run[i], poly.back()) > 1e-9) poly.push_back(run[i]);
    if (poly.size() < 2) return {false, {}, 0};
    return {true, poly, side};
}

double coupled_pct(const std::vector<Point>& poly_p, const std::vector<Point>& poly_n,
                   double offset) {
    if (poly_p.size() < 2 || poly_n.size() < 2) return 0.0;
    double tol = offset * 0.6 + 1e-6;
    double total = 0.0, coupled = 0.0;
    for (size_t i = 0; i + 1 < poly_p.size(); ++i) {
        Point a = poly_p[i], b = poly_p[i + 1];
        double seg = dist(a, b);
        if (seg <= 1e-9) continue;
        total += seg;
        Point mid{(a.first + b.first) / 2.0, (a.second + b.second) / 2.0};
        double dmin = std::numeric_limits<double>::infinity();
        for (size_t j = 0; j + 1 < poly_n.size(); ++j)
            dmin = std::min(dmin, point_seg_dist(mid, poly_n[j], poly_n[j + 1]));
        if (std::abs(dmin - offset) <= tol) coupled += seg;
    }
    return total > 0 ? 100.0 * coupled / total : 0.0;
}

bool crosses_partner(const std::vector<Point>& poly, const std::vector<json>& partner_tracks) {
    for (size_t i = 0; i + 1 < poly.size(); ++i) {
        Point a = poly[i], b = poly[i + 1];
        for (const auto& t : partner_tracks) {
            if (t.value("kind", std::string("segment")) != "segment") continue;
            Point c{getf(t["p1"][0]), getf(t["p1"][1])};
            Point d{getf(t["p2"][0]), getf(t["p2"][1])};
            if (seg_seg_dist(a, b, c, d) <= 1e-9) return true;
        }
    }
    return false;
}

// rectangular accordion meander. returns {ok, poly}.
std::pair<bool, std::vector<Point>> meander(const std::vector<Point>& poly, double extra,
                                            double width, int side) {
    if (extra <= 0 || poly.size() < 2) return {true, poly};
    int best_i = -1;
    double best_len = 0.0;
    for (size_t i = 0; i + 1 < poly.size(); ++i) {
        double d = dist(poly[i], poly[i + 1]);
        if (d > best_len) {
            best_len = d;
            best_i = (int)i;
        }
    }
    double min_amp = std::max(width, 0.2);
    if (best_i < 0 || best_len < 4.0 * min_amp) return {false, {}};
    Point a = poly[best_i], b = poly[best_i + 1];
    double dx = b.first - a.first, dy = b.second - a.second;
    double seg_len = std::hypot(dx, dy);
    double ux = dx / seg_len, uy = dy / seg_len;
    double sgn = side >= 0 ? 1.0 : -1.0;
    double nx = -uy * sgn, ny = ux * sgn;
    double usable = seg_len * 0.9;
    int teeth = std::max(1, (int)std::floor(extra / (2.0 * min_amp)));
    teeth = std::min(teeth, MAX_MEANDER_TEETH);
    double amp = extra / (2.0 * teeth);
    double tp = 2.0 * amp;
    double span = teeth * tp;
    if (span > usable) return {false, {}};
    double start_off = (seg_len - span) / 2.0;
    std::vector<Point> mid{a};
    auto at = [&](double off, double lift) -> Point {
        return {a.first + ux * off + nx * lift, a.second + uy * off + ny * lift};
    };
    double pos = start_off;
    mid.push_back(at(pos, 0.0));
    double half = tp / 2.0;
    for (int k = 0; k < teeth; ++k) {
        mid.push_back(at(pos, amp));
        mid.push_back(at(pos + half, amp));
        mid.push_back(at(pos + half, 0.0));
        mid.push_back(at(pos + tp, 0.0));
        pos += tp;
    }
    mid.push_back(b);
    std::vector<Point> out;
    for (int i = 0; i < best_i; ++i) out.push_back(poly[i]);
    out.insert(out.end(), mid.begin(), mid.end());
    for (size_t i = best_i + 2; i < poly.size(); ++i) out.push_back(poly[i]);
    return {true, out};
}

std::pair<bool, std::vector<Point>> meander_away(Ctx& ctx, const std::vector<Point>& poly,
                                                 double extra, double width,
                                                 const std::string& layer, const std::string& net,
                                                 const std::string& partner, int away) {
    std::vector<int> sides;
    if (away == 1 || away == -1)
        sides = {away};
    else
        sides = {1, -1};
    for (int s : sides) {
        auto [ok, cand] = meander(poly, extra, width, s);
        if (!ok) continue;
        if (!poly_clear_of_others(ctx, cand, layer, net, partner)) continue;
        if (crosses_partner(cand, ctx.reg.tracks_of(partner))) continue;
        return {true, cand};
    }
    return {false, {}};
}

// Route the pair's longest connection coupled and register both members; returns the
// per-pair stats. Other connections of the two nets are left to the net router; `used`
// collects the airwire indices routed here.
json route_diff_pair_into(Ctx& ctx, const std::vector<Air>& airwires, const std::string& net_p,
                          const std::string& net_n, const json& opts,
                          std::set<size_t>& used) {
    json stats = {{"nets", json::array({net_p, net_n})}, {"routed", false},
                  {"length_p", 0.0},                      {"length_n", 0.0},
                  {"skew_mm", 0.0},                       {"coupled_pct", 0.0}};
    const Air* air_p = nullptr;
    const Air* air_n = nullptr;
    size_t ip = 0, in = 0;
    for (size_t i = 0; i < airwires.size(); ++i) {
        const Air& a = airwires[i];
        if (a.net == net_p && (!air_p || a.len() > air_p->len())) {
            air_p = &a;
            ip = i;
        }
        if (a.net == net_n && (!air_n || a.len() > air_n->len())) {
            air_n = &a;
            in = i;
        }
    }
    if (!air_p) return stats;

    json override_gap = opts.contains("diff_gap") ? opts["diff_gap"] : json(nullptr);
    double gap = diff_gap_of(ctx.board, json(net_p), override_gap);
    double wp = ctx.rules.of(net_p).width;
    double wn = ctx.rules.of(net_n).width;
    double offset = gap + wp / 2.0 + wn / 2.0;
    double length_tol =
        opts.contains("length_tol") ? getf(opts["length_tol"]) : DEFAULT_LENGTH_TOL;

    Geometry gp;
    if (connect(ctx, net_p, air_p->p1, air_p->p2, RouteOpts{wp}, gp) != Fail::none)
        return stats;
    ctx.reg.add(net_p, gp.tracks, gp.vias, gp.cells);
    used.insert(ip);

    std::vector<Point> poly_p = polyline_of(gp.tracks);
    std::string layer =
        !gp.tracks.empty() ? gp.tracks[0]["layer"].get<std::string>() : ctx.grid.layers[0];

    bool coupled = false;
    int coupled_side = 0;
    bool have_gn = false;
    if (!poly_p.empty() && air_n && gp.vias.empty()) {
        auto [ok, cand, side] = couple_complement(poly_p, *air_n, offset);
        coupled_side = side;
        if (ok && poly_clear_of_others(ctx, cand, layer, net_n, net_p)) {
            auto tn = polyline_to_tracks(cand, json(net_n), wn, layer, ctx.tcnt);
            ctx.reg.add(net_n, tn, {});
            have_gn = true;
            coupled = true;
        }
    }
    if (!have_gn && air_n) {
        Geometry gn;
        if (connect(ctx, net_n, air_n->p1, air_n->p2, RouteOpts{wn}, gn) == Fail::none) {
            ctx.reg.add(net_n, gn.tracks, gn.vias, gn.cells);
            have_gn = true;
        }
    }
    if (!have_gn) {
        // half a pair is not a pair: both nets go back to be routed one by one
        ctx.reg.pop(net_p);
        used.erase(ip);
        return stats;
    }
    used.insert(in);

    poly_p = polyline_of(ctx.reg.tracks_of(net_p));
    std::vector<Point> poly_n = polyline_of(ctx.reg.tracks_of(net_n));
    double len_p = polyline_length(poly_p);
    double len_n = polyline_length(poly_n);
    double skew = std::abs(len_p - len_n);
    if (skew > length_tol) {
        const bool p_short = len_p < len_n;
        const std::string short_net = p_short ? net_p : net_n;
        const std::string partner = p_short ? net_n : net_p;
        const std::vector<Point> short_poly = p_short ? poly_p : poly_n;
        const double short_w = p_short ? wp : wn;
        const int away = coupled_side ? (p_short ? -coupled_side : coupled_side) : 0;
        auto [ok, new_poly] =
            meander_away(ctx, short_poly, skew, short_w, layer, short_net, partner, away);
        if (ok) {
            ctx.reg.set_tracks(short_net, polyline_to_tracks(new_poly, json(short_net), short_w,
                                                             layer, ctx.tcnt));
            if (p_short) {
                poly_p = polyline_of(ctx.reg.tracks_of(net_p));
                len_p = polyline_length(poly_p);
            } else {
                poly_n = polyline_of(ctx.reg.tracks_of(net_n));
                len_n = polyline_length(poly_n);
            }
        }
        skew = std::abs(len_p - len_n);
    }

    stats["routed"] = true;
    stats["length_p"] = round4(len_p);
    stats["length_n"] = round4(len_n);
    stats["skew_mm"] = round4(skew);
    stats["coupled_pct"] = coupled ? py_round_n(coupled_pct(poly_p, poly_n, offset), 1) : 0.0;
    return stats;
}

// ── pours ───────────────────────────────────────────────────────────────────────
// Nets that own a copper pour: they connect through it, so their pads get stitched to the
// pour (a short track and/or via) instead of being routed to each other as traces.
std::set<std::string> pour_nets(const json& board, const std::vector<std::string>& layers) {
    std::set<std::string> out;
    if (!board.contains("zones") || !board["zones"].is_array()) return out;
    for (const auto& z : board["zones"]) {
        if (!z.contains("net") || !z["net"].is_string() || z["net"].get<std::string>().empty())
            continue;
        if (z.value("keepout", false) || z.value("rule_area", false)) continue;
        std::vector<std::string> zl;
        if (z.contains("layer") && z["layer"].is_string())
            zl.push_back(z["layer"].get<std::string>());
        if (z.contains("layers") && z["layers"].is_array())
            for (const auto& l : z["layers"])
                if (l.is_string()) zl.push_back(l.get<std::string>());
        for (const auto& l : zl)
            if (std::find(layers.begin(), layers.end(), l) != layers.end())
                out.insert(z["net"].get<std::string>());
    }
    return out;
}

double polygon_area(const json& poly) {
    if (!poly.is_array() || poly.size() < 3) return 0.0;
    double a = 0.0;
    for (size_t i = 0; i < poly.size(); ++i) {
        const json& p = poly[i];
        const json& q = poly[(i + 1) % poly.size()];
        a += getf(p[0]) * getf(q[1]) - getf(q[0]) * getf(p[1]);
    }
    return std::abs(a) / 2.0;
}

// Raster of the grid cells inside `poly` that keep `inset` from its boundary.
std::vector<char> polygon_cells(const Grid& grid, const json& poly, double inset) {
    std::vector<char> in(grid.cells(), 0);
    std::vector<std::pair<Point, Point>> edges;
    for (size_t i = 0; i < poly.size(); ++i) {
        const json& p = poly[i];
        const json& q = poly[(i + 1) % poly.size()];
        edges.push_back({{getf(p[0]), getf(p[1])}, {getf(q[0]), getf(q[1])}});
    }
    std::vector<double> xs;
    for (int iy = 0; iy < grid.ny; ++iy) {
        const double y = grid.miny + iy * grid.pitch;
        xs.clear();
        for (const auto& [a, b] : edges)
            if ((a.second > y) != (b.second > y))
                xs.push_back(a.first +
                             (y - a.second) * (b.first - a.first) / (b.second - a.second));
        std::sort(xs.begin(), xs.end());
        for (size_t k = 0; k + 1 < xs.size(); k += 2) {
            const int ix0 = std::max(0, (int)std::ceil((xs[k] - grid.minx) / grid.pitch));
            const int ix1 =
                std::min(grid.nx - 1, (int)std::floor((xs[k + 1] - grid.minx) / grid.pitch));
            for (int ix = ix0; ix <= ix1; ++ix) in[grid.idx(ix, iy)] = 1;
        }
    }
    const int r = (int)std::ceil(inset / grid.pitch);
    if (r <= 0) return in;
    std::vector<char> out(in.size(), 0);
    for (int iy = 0; iy < grid.ny; ++iy)
        for (int ix = 0; ix < grid.nx; ++ix) {
            if (!in[grid.idx(ix, iy)]) continue;
            bool ok = true;
            for (int dy = -r; dy <= r && ok; ++dy)
                for (int dx = -r; dx <= r && ok; ++dx) {
                    if (dx * dx + dy * dy > r * r) continue;
                    const int x = ix + dx, y = iy + dy;
                    if (x < 0 || y < 0 || x >= grid.nx || y >= grid.ny || !in[grid.idx(x, y)])
                        ok = false;
                }
            out[grid.idx(ix, iy)] = ok;
        }
    return out;
}

bool point_in_poly(const Point& p, const json& poly) {
    bool inside = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const double xi = getf(poly[i][0]), yi = getf(poly[i][1]);
        const double xj = getf(poly[j][0]), yj = getf(poly[j][1]);
        if ((yi > p.second) != (yj > p.second) &&
            p.first < (xj - xi) * (p.second - yi) / (yj - yi) + xi)
            inside = !inside;
    }
    return inside;
}

json with_routing(const json& board, const Registry& reg) {
    json routed = board;
    json tlist = routed.contains("tracks") && routed["tracks"].is_array() ? routed["tracks"]
                                                                         : json::array();
    for (const auto& t : reg.all_tracks()) tlist.push_back(t);
    routed["tracks"] = std::move(tlist);
    json vlist =
        routed.contains("vias") && routed["vias"].is_array() ? routed["vias"] : json::array();
    for (const auto& v : reg.all_vias()) vlist.push_back(v);
    routed["vias"] = std::move(vlist);
    return routed;
}

// Connect each pad of a pour net that its pours do not reach to the pour: a short track to a
// spot inside the net's largest filled area on some layer, with a via when that area is on
// another layer. Returns the number of stitches placed.
int stitch_to_pour(Ctx& ctx, const std::string& net, const json& filled_board,
                   const std::vector<Air>& open, double width) {
    const Grid& grid = ctx.grid;
    const NetRule& rule = ctx.rules.of(net);
    const int L = grid.n_layers(), N = grid.cells();
    if (!filled_board.contains("zones") || !filled_board["zones"].is_array()) return 0;
    // the largest filled area of the net on each layer; the pointers are into the board
    std::vector<const json*> main_poly(L, nullptr);
    std::vector<double> best(L, 0.0);
    for (const auto& z : filled_board["zones"]) {
        if (z.value("net", json()) != json(net) || !z.contains("filled_polys") ||
            !z["filled_polys"].is_array())
            continue;
        const int li = grid.layer_index(z.value("layer", std::string()));
        if (li < 0) continue;
        for (const auto& poly : z["filled_polys"]) {
            const double a = polygon_area(poly);
            if (a > best[li]) {
                best[li] = a;
                main_poly[li] = &poly;
            }
        }
    }
    const double inset = std::max(rule.via_dia / 2.0, width / 2.0) + grid.pitch * 0.5;
    std::vector<std::vector<char>> inside(L);
    bool any_pour = false;
    for (int li = 0; li < L; ++li)
        if (main_poly[li]) {
            inside[li] = polygon_cells(grid, *main_poly[li], inset);
            any_pour = true;
        }
    if (!any_pour) return 0;

    std::set<Point> pads;
    for (const auto& a : open) {
        pads.insert(a.p1);
        pads.insert(a.p2);
    }
    const json jn(net);
    const RouteOpts ro{width};
    NetMaps m;  // other nets do not change while this one stitches
    net_maps(ctx, net, ro, m);
    int placed = 0;
    for (const Point& pad : pads) {
        if (ctx.dl.expired()) break;
        const auto shapes = terminal_shapes(grid, pad, jn);
        bool poured = false;  // the pad sits in a pour on its own layer already
        for (int li = 0; li < L; ++li)
            poured = poured || (shapes[li] && main_poly[li] && point_in_poly(pad, *main_poly[li]));
        if (poured) continue;
        const Terminals term = terminal_nodes(grid, m.blocked, pad, jn, m.halo, width, &m.obstacles);
        if (term.nodes.empty()) continue;
        ctx.astar.ensure((size_t)N * L);
        ctx.astar.new_goals();
        bool any = false;
        for (int li = 0; li < L; ++li) {
            if (inside[li].empty()) continue;
            for (int c = 0; c < N; ++c)
                if (inside[li][c] && !m.blocked[li][c]) {
                    ctx.astar.add_goal(li * N + c);
                    any = true;
                }
        }
        // the net's own copper already in a pour counts as reaching it: a track on the
        // pour's layer, or a via there from any layer
        if (auto own = ctx.reg.nets.find(net); own != ctx.reg.nets.end()) {
            for (int node : own->second->cells) {
                const int li = node / N, c = node % N;
                if (!inside[li].empty() && inside[li][c] && !m.blocked[li][c]) {
                    ctx.astar.add_goal(node);
                    any = true;
                }
            }
            for (const auto& v : own->second->vias) {
                const auto [ix, iy] = grid.nearest_cell({getf(v["at"][0]), getf(v["at"][1])});
                const int c = grid.idx(ix, iy);
                bool in_pour = false;
                for (int li = 0; li < L; ++li)
                    in_pour = in_pour || (!inside[li].empty() && inside[li][c]);
                if (in_pour)
                    for (int li = 0; li < L; ++li)
                        if (!m.blocked[li][c]) ctx.astar.add_goal(li * N + c);
            }
        }
        if (!any) break;
        SearchSpec sp;
        sp.blocked = &m.blocked;
        sp.via_blocked = &m.via_blocked;
        sp.regions = &m.regions;
        sp.via_cost = ctx.via_cost;
        sp.bend_cost = ctx.bend_cost;
        sp.via_gap_cells = (rule.via_drill + ctx.hole_gap()) / grid.pitch;
        sp.use_heuristic = false;
        std::vector<int> path;
        if (!astar(grid, ctx.astar, sp, term.nodes, ctx.dl, path)) continue;
        Geometry g = path_to_geometry(grid, path, jn, width, ctx.tcnt, ctx.vcnt, rule.via_dia,
                                      rule.via_drill, stub_head(term, path.front(), pad), {});
        if (g.tracks.empty() && g.vias.empty()) continue;
        ctx.reg.add(net, g.tracks, g.vias, g.cells);
        if (!g.vias.empty()) ctx.mark_own_holes(net, m.via_blocked);
        ++placed;
    }
    return placed;
}

// A stitch is a short fanout from a pad to a via into the plane, so it need not be as wide
// as the net's class (a 2.5 mm power class out of a 0.4 mm HTSSOP pad, #436): no wider than
// the narrowest pad it leaves, and never under the board's minimum track width.
double stitch_width(Ctx& ctx, const std::string& net, const std::vector<Air>& open) {
    const double width = ctx.rules.of(net).width;
    double w = width;
    const json jn(net);
    for (const auto& a : open)
        for (const Point& at : {a.p1, a.p2})
            for (const Shape* s : terminal_shapes(ctx.grid, at, jn))
                if (s) {
                    double x0, y0, x1, y1;
                    shape_bbox(*s, x0, y0, x1, y1);
                    w = std::min(w, std::min(x1 - x0, y1 - y0));
                    break;
                }
    return std::min(width, std::max(ctx.neck_min, w));
}

// Edge gap between two board copper shapes (pads, vias, locked tracks); negative overlap
// reads as 0.
double static_gap(const Shape& a, const Shape& b) {
    const bool as = a.kind == "seg", bs = b.kind == "seg";
    if (as || bs) {
        const Shape& sg = as ? a : b;
        const Shape& o = as ? b : a;
        if (as && bs) return std::max(0.0, copper_gap(a, b));
        return std::max(0.0, segment_shape_dist(o, sg.p1, sg.p2) - sg.margin);
    }
    if (a.kind == "circle" && b.kind == "circle") return std::max(0.0, copper_gap(a, b));
    if (a.kind == "circle") return std::max(0.0, shape_dist(b, a.center) - a.margin);
    if (b.kind == "circle") return std::max(0.0, shape_dist(a, b.center) - b.margin);
    if (a.poly.empty() || b.poly.empty()) return 0.0;
    // two convex pad polygons: one inside the other, or the nearest edge of b
    if (shape_dist(a, b.poly.front()) <= 0.0 || shape_dist(b, a.poly.front()) <= 0.0) return 0.0;
    double d = std::numeric_limits<double>::infinity();
    const size_t n = b.poly.size();
    for (size_t i = 0; i < n; ++i)
        d = std::min(d, segment_shape_dist(a, b.poly[i], b.poly[(i + 1) % n]) - b.margin);
    return std::max(0.0, d);
}

// Nets with a pad closer to another net's copper than their clearance allows, with a reason
// naming the pair: placement errors no route can fix.
std::map<std::string, std::string> crowded_pads(const Grid& grid) {
    std::map<std::string, std::string> out;
    std::map<std::pair<long, long>, std::string> pad_names;  // by position: "C1.2"
    auto pos_key = [](const Point& p) {
        return std::pair<long, long>{std::lround(p.first * 1000), std::lround(p.second * 1000)};
    };
    if (grid.board.contains("footprints") && grid.board["footprints"].is_array())
        for (const auto& fp : grid.board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            const std::string ref = fp.value("ref", fp.value("id", std::string()));
            for (const auto& pad : fp["pads"]) {
                auto [wx, wy] = schema::pad_world(fp, pad);
                std::string num = pad.contains("number") && pad["number"].is_string()
                                      ? pad["number"].get<std::string>()
                                      : pad.value("id", std::string());
                pad_names[pos_key({wx, wy})] = ref + "." + num;
            }
        }
    auto name_of = [&](const Shape& sh) {
        auto it = pad_names.find(pos_key(sh.loc));
        return it != pad_names.end() ? it->second : sh.item_id;
    };
    for (int li = 0; li < grid.n_layers(); ++li) {
        struct Item {
            const Shape* shape;
            double clearance, x0, y0, x1, y1;
        };
        std::vector<Item> items;
        for (const Shape& s : grid.static_by_layer[li]) {
            if (!s.net.is_string()) continue;
            Item it{&s, grid.clearance_of_net(s.net), 0, 0, 0, 0};
            shape_bbox(s, it.x0, it.y0, it.x1, it.y1);
            items.push_back(it);
        }
        for (size_t i = 0; i < items.size(); ++i)
            for (size_t j = i + 1; j < items.size(); ++j) {
                const Item &p = items[i], &q = items[j];
                const double need = std::max(p.clearance, q.clearance);
                if (q.x0 > p.x1 + need || q.x1 < p.x0 - need || q.y0 > p.y1 + need ||
                    q.y1 < p.y0 - need)
                    continue;
                const Shape& a = *p.shape;
                const Shape& b = *q.shape;
                if (same_net(a.net, b.net)) continue;
                const double gap = static_gap(a, b);
                if (gap >= need - 1e-6) continue;
                char buf[64];
                std::snprintf(buf, sizeof buf, "%.2f", gap);
                const std::string what = gap <= 0.0 ? "overlaps" : std::string("is ") + buf +
                                                                       " mm from";
                for (const auto* p : {&a, &b}) {
                    const Shape& o = p == &a ? b : a;
                    const std::string net = p->net.get<std::string>();
                    if (out.count(net)) continue;
                    out[net] = "pad " + name_of(*p) + " " + what + " " + name_of(o) + " of net " +
                               o.net.get<std::string>() + " on " + grid.layers[li] +
                               " (clearance " + std::to_string(need).substr(0, 4) +
                               " mm): move the parts apart; no route can be legal there";
                }
            }
    }
    return out;
}

double grid_pitch(const json& board, const json& opts) {
    double pitch = opts.contains("pitch") ? getf(opts["pitch"]) : DEFAULT_PITCH;
    long max_cells = opts.contains("max_grid_cells") ? (long)getf(opts["max_grid_cells"])
                                                      : MAX_GRID_CELLS;
    auto [minx, miny, maxx, maxy] = board_bbox(board);
    double w = maxx - minx, hgt = maxy - miny;
    while (pitch > 0 && ((long)((long)(w / pitch) + 1) * ((long)(hgt / pitch) + 1)) > max_cells)
        pitch *= 1.5;
    return pitch;
}

// Which copper layers are planes rather than signal layers. With an explicit `layers` option
// those are the signal layers and every other one is a plane. Otherwise a plane is a layer
// whose layer_roles entry is plane_gnd / plane_pwr, or an inner layer carrying a pour: a
// 4-layer board with a GND pour on In1.Cu got 595 signal tracks there (#375). A plane keeps
// its own pour nets, whose pads still stitch to it; signals cross it only in vias.
json mark_planes(Ctx& ctx, const json& board, const json& opts) {
    const Grid& grid = ctx.grid;
    const int L = grid.n_layers();
    std::vector<std::set<std::string>> zone_nets(L);
    if (board.contains("zones") && board["zones"].is_array())
        for (const auto& z : board["zones"]) {
            if (!z.contains("net") || !z["net"].is_string() || z["net"].get<std::string>().empty() ||
                z.value("keepout", false) || z.value("rule_area", false))
                continue;
            std::vector<std::string> zl;
            if (z.contains("layer") && z["layer"].is_string()) zl.push_back(z["layer"].get<std::string>());
            if (z.contains("layers") && z["layers"].is_array())
                for (const auto& l : z["layers"])
                    if (l.is_string()) zl.push_back(l.get<std::string>());
            for (const auto& l : zl) {
                const int li = grid.layer_index(l);
                if (li >= 0) zone_nets[li].insert(z["net"].get<std::string>());
            }
        }
    std::vector<char> plane(L, 0);
    if (opts.contains("layers") && opts["layers"].is_array() && !opts["layers"].empty()) {
        std::set<std::string> signal;
        for (const auto& l : opts["layers"])
            if (l.is_string()) signal.insert(l.get<std::string>());
        for (int li = 0; li < L; ++li) plane[li] = !signal.count(grid.layers[li]);
    } else {
        const json* roles = nullptr;
        if (board.contains("rules") && board["rules"].is_object() &&
            board["rules"].contains("layer_roles") && board["rules"]["layer_roles"].is_object())
            roles = &board["rules"]["layer_roles"];
        for (int li = 0; li < L; ++li) {
            const std::string& id = grid.layers[li];
            if (roles && roles->contains(id) && (*roles)[id].is_string()) {
                plane[li] = (*roles)[id].get<std::string>().rfind("plane", 0) == 0;
                continue;
            }
            plane[li] = li > 0 && li + 1 < L && !zone_nets[li].empty();
        }
    }
    json out = json::object();
    if (std::find(plane.begin(), plane.end(), 1) == plane.end()) return out;
    if (std::count(plane.begin(), plane.end(), 1) == L) return out;  // nowhere left to route
    ctx.plane = plane;
    ctx.plane_nets = zone_nets;
    for (int li = 0; li < L; ++li)
        if (plane[li]) out[grid.layers[li]] = json(std::vector<std::string>(
                           zone_nets[li].begin(), zone_nets[li].end()));
    return out;
}

// The pours on inner signal layers (an inner layer opened to signals with `layers`, #439):
// their nets connect only through them, and a track across one can cut it into islands
// whose stitched pads no longer reach each other. Records each pour's outline cells for the
// router's pour cost; returns {layer: [pour nets]}.
json mark_open_pours(Ctx& ctx, const json& board) {
    const Grid& grid = ctx.grid;
    const int L = grid.n_layers();
    json out = json::object();
    if (!board.contains("zones") || !board["zones"].is_array() || L < 3) return out;
    std::vector<std::vector<short>> owner(L);
    std::vector<std::string> names;
    for (const auto& z : board["zones"]) {
        if (!z.contains("net") || !z["net"].is_string() || z["net"].get<std::string>().empty() ||
            z.value("keepout", false) || z.value("rule_area", false) || !z.contains("polygon") ||
            !z["polygon"].is_array() || z["polygon"].size() < 3)
            continue;
        const std::string net = z["net"].get<std::string>();
        std::vector<std::string> zl;
        if (z.contains("layer") && z["layer"].is_string()) zl.push_back(z["layer"].get<std::string>());
        if (z.contains("layers") && z["layers"].is_array())
            for (const auto& l : z["layers"])
                if (l.is_string()) zl.push_back(l.get<std::string>());
        std::vector<char> cells;  // the outline, rasterised once per zone
        for (const auto& l : zl) {
            const int li = grid.layer_index(l);
            if (li <= 0 || li + 1 >= L || ((size_t)li < ctx.plane.size() && ctx.plane[li])) continue;
            auto it = std::find(names.begin(), names.end(), net);
            const short id = (short)(it - names.begin());
            if (it == names.end()) names.push_back(net);
            if (cells.empty()) cells = polygon_cells(grid, z["polygon"], 0.0);
            if (owner[li].empty()) owner[li].assign(grid.cells(), -1);
            for (int c = 0; c < grid.cells(); ++c)
                if (cells[c]) owner[li][c] = owner[li][c] == -1 || owner[li][c] == id ? id : -2;
            auto& listed = out[grid.layers[li]];
            if (!listed.is_array()) listed = json::array();
            if (std::find(listed.begin(), listed.end(), json(net)) == listed.end()) listed.push_back(net);
        }
    }
    if (names.empty()) return out;
    ctx.pour_owner = std::move(owner);
    ctx.pour_names = std::move(names);
    return out;
}

struct FloorGuard {
    double prev;
    explicit FloorGuard(const json& opts) : prev(g_clearance_floor) {
        double floor = 0.0;
        if (opts.contains("min_clearance") && opts["min_clearance"].is_number())
            floor = getf(opts["min_clearance"]);
        else if (opts.contains("min_clearance_mm") && opts["min_clearance_mm"].is_number())
            floor = getf(opts["min_clearance_mm"]);
        g_clearance_floor = std::max(0.0, floor);
    }
    ~FloorGuard() { g_clearance_floor = prev; }
};

}  // namespace

// ── public API ──────────────────────────────────────────────────────────────────
json autoroute(const json& board, const json& opts_in) {
    json opts = opts_in.is_object() ? opts_in : json::object();
    json report = {
        {"routed", json::array()},
        {"failed", json::array()},
        {"failed_detail", json::array()},
        {"length_mm", 0.0},
        {"airwires_before", 0},
        {"airwires_after", 0},
        {"vias", 0},
        {"grid", json::object()},
        {"ripup_iterations", 0},
        {"diff_pairs", json::array()},
        {"pour_stitches", 0},
        {"power_nets", json::object()},
        {"elapsed_s", 0.0},
        {"timed_out", false},
        {"note",
         "grid (Lee/A*) router over every signal copper layer (planes keep their pours): orthogonal tracks + through-vias, each net grown as a tree, "
         "negotiated-congestion rip-up and reroute, pour nets stitched to their pour, "
         "parallel-offset differential pairs; failed nets are reported with the reason"},
    };
    json out = {{"tracks", json::array()}, {"vias", json::array()}, {"report", report}};
    FloorGuard floor_guard(opts);
    if (!schema::is_board(board)) return out;

    const json airwires_j = ratsnest(board);
    out["report"]["airwires_before"] = (int)airwires_j.size();
    if (airwires_j.empty()) {
        double pitch0 = opts.contains("pitch") ? getf(opts["pitch"]) : DEFAULT_PITCH;
        out["report"]["grid"] = {{"pitch", pitch0}, {"nx", 0}, {"ny", 0}};
        return out;
    }
    std::vector<Air> airwires;
    std::set<std::string> only;  // internal: the fine pass routes just these nets
    if (opts.contains("only_nets") && opts["only_nets"].is_array())
        for (const auto& n : opts["only_nets"])
            if (n.is_string()) only.insert(n.get<std::string>());
    std::set<std::string> skip;  // nets the caller leaves alone (e.g. ones a pour serves)
    if (opts.contains("skip_nets") && opts["skip_nets"].is_array())
        for (const auto& n : opts["skip_nets"])
            if (n.is_string()) skip.insert(n.get<std::string>());
    for (const auto& a : airwires_j) {
        const std::string net = a["net"].get<std::string>();
        if ((only.empty() || only.count(net)) && !skip.count(net)) airwires.push_back(air_of(a));
    }
    if (airwires.empty()) return out;

    Rules rules(board);
    Grid grid(board, rules, grid_pitch(board, opts));
    out["report"]["grid"] = {{"pitch", round4(grid.pitch)},
                             {"nx", grid.nx},
                             {"ny", grid.ny},
                             {"layers", grid.n_layers()}};

    Ctx ctx(board, rules, grid, opts.contains("via_cost") ? getf(opts["via_cost"]) : VIA_COST,
            opts.contains("bend_cost") ? getf(opts["bend_cost"]) : BEND_COST);
    out["report"]["plane_layers"] = mark_planes(ctx, board, opts);
    if (opts.contains("pour_cost")) ctx.pour_cost = std::max(0.0, getf(opts["pour_cost"]));
    if (ctx.pour_cost > 0) {
        const json open_pours = mark_open_pours(ctx, board);
        if (!open_pours.empty()) out["report"]["open_pours"] = open_pours;
    }
    const double budget_s =
        opts.contains("time_budget_s") ? getf(opts["time_budget_s"]) : DEFAULT_TIME_BUDGET_S;
    ctx.dl.set(budget_s);
    ctx.neckdown = opts.value("neckdown", true);
    if (board.contains("rules") && board["rules"].is_object() &&
        board["rules"].contains("track_width_min"))
        ctx.neck_min = std::max(0.05, getf(board["rules"]["track_width_min"], 0.15));
    const int ripup_passes = std::max(
        0, opts.contains("ripup_passes") ? (int)getf(opts["ripup_passes"]) : DEFAULT_RIPUP_PASSES);
    const double power_width =
        opts.contains("power_width") ? getf(opts["power_width"]) : DEFAULT_POWER_WIDTH;
    const bool stitch = opts.value("stitch_pours", true);

    // 1) differential pairs first
    const auto diff_pairs = resolve_diff_pairs(airwires, opts);
    std::set<size_t> used;
    for (const auto& [np_net, nn_net] : diff_pairs)
        out["report"]["diff_pairs"].push_back(
            route_diff_pair_into(ctx, airwires, np_net, nn_net, opts, used));

    // 2) every other connection, net by net, shortest span first. Pour nets wait for their
    // pour; a net that is ripped up later is rerouted with all its connections.
    std::set<std::string> pours =
        stitch ? pour_nets(board, grid.layers) : std::set<std::string>{};
    for (const auto& n : skip) pours.erase(n);  // skip_nets leaves a pour net alone too (#431)
    std::map<std::string, std::vector<Air>> all_by_net, by_net;
    for (size_t i = 0; i < airwires.size(); ++i) {
        all_by_net[airwires[i].net].push_back(airwires[i]);
        if (!used.count(i)) by_net[airwires[i].net].push_back(airwires[i]);
    }
    std::vector<std::string> order;
    std::map<std::string, double> span;  // half-perimeter of the net's airwire box
    for (const auto& [net, airs] : all_by_net) {
        double x0 = 1e18, y0 = 1e18, x1 = -1e18, y1 = -1e18;
        for (const auto& a : airs)
            for (const Point& p : {a.p1, a.p2}) {
                x0 = std::min(x0, p.first);
                y0 = std::min(y0, p.second);
                x1 = std::max(x1, p.first);
                y1 = std::max(y1, p.second);
            }
        span[net] = (x1 - x0) + (y1 - y0);
        if (!pours.count(net) && by_net.count(net)) order.push_back(net);
    }
    std::stable_sort(order.begin(), order.end(), [&](const std::string& a, const std::string& b) {
        if (span[a] != span[b]) return span[a] < span[b];
        return a < b;
    });
    NetMaps maps;  // of the net being routed
    std::map<std::string, std::vector<std::pair<Air, Fail>>> failed;
    for (const auto& net : order) {
        auto f = route_net_best(ctx, net, by_net[net], power_width, false, 0.0, maps);
        if (!f.empty()) failed[net] = std::move(f);
    }

    // 3) negotiated congestion (PathFinder): every net is rerouted through the others at a
    // price that rises each round on contested cells, until no two nets share room. Each
    // round is also made legal (the nets still in conflict are ripped up and rerouted
    // strictly) and the best legal state seen is kept.
    int iterations = 0;
    std::set<std::string> fixed;  // routed differential pairs keep their coupled tracks
    for (const auto& dp : out["report"]["diff_pairs"])
        if (dp.value("routed", false))
            for (const auto& n : dp["nets"]) fixed.insert(n.get<std::string>());
    auto unrouted = [&](const std::map<std::string, std::vector<std::pair<Air, Fail>>>& f) {
        size_t n = 0;
        for (const auto& [net, airs] : f) n += airs.size();
        return n;
    };
    if (ripup_passes > 0 && !failed.empty()) {
        std::vector<std::string> nets;
        for (const auto& net : order)
            if (!fixed.count(net)) nets.push_back(net);
        Registry best_reg = ctx.reg;
        auto best_failed = failed;
        size_t best_count = unrouted(failed);
        ctx.history.assign((size_t)grid.cells() * grid.n_layers(), 0.f);
        const int rounds = ripup_passes * NEGOTIATION_ROUNDS_PER_PASS;
        double pres = 0.5;
        int stale = 0;
        for (int round = 0; round < rounds && best_count > 0 && !ctx.dl.expired(); ++round) {
            // failed nets first, then the longest
            std::stable_sort(nets.begin(), nets.end(),
                             [&](const std::string& a, const std::string& b) {
                                 const bool fa = failed.count(a), fb = failed.count(b);
                                 if (fa != fb) return fa;
                                 if (span[a] != span[b]) return span[a] > span[b];
                                 return a < b;
                             });
            // only the nets that failed or share room are rerouted: the rest see no change
            std::map<std::string, std::vector<std::pair<Air, Fail>>> soft_failed;
            for (const auto& net : nets) {
                if (ctx.dl.expired()) break;
                if (!failed.count(net)) continue;
                ++iterations;
                ctx.reg.pop(net);
                auto f = route_net_best(ctx, net, all_by_net[net], power_width, true, pres, maps);
                if (!f.empty()) soft_failed[net] = std::move(f);
            }
            if (ctx.dl.expired()) break;
            // the nets that share room, and the cells they fight over
            std::map<std::string, int> conflicts;
            for (const auto& net : nets) {
                if (!ctx.reg.nets.count(net)) continue;
                const auto victims = conflicting_nets(ctx, net);
                if (victims.empty()) continue;
                conflicts[net] = (int)victims.size();
                for (int node : ctx.reg.nets[net]->cells) ctx.history[node] += 0.5f;
            }
            // legalize: rip the most conflicted nets until none conflict, reroute them strictly
            Registry soft_state = ctx.reg;
            auto legal_failed = soft_failed;
            std::vector<std::pair<int, std::string>> worst;
            for (const auto& [net, n] : conflicts) worst.push_back({-n, net});
            std::sort(worst.begin(), worst.end());
            std::vector<std::string> ripped;
            for (const auto& [neg, net] : worst) {
                if (conflicting_nets(ctx, net).empty()) continue;
                ctx.reg.pop(net);
                ripped.push_back(net);
            }
            for (const auto& net : ripped) {
                if (ctx.dl.expired()) break;
                auto f = route_net_best(ctx, net, all_by_net[net], power_width, false, 0.0, maps);
                if (f.empty())
                    legal_failed.erase(net);
                else
                    legal_failed[net] = std::move(f);
            }
            const size_t n = unrouted(legal_failed);
            if (n < best_count) {
                best_count = n;
                best_reg = ctx.reg;
                best_failed = legal_failed;
                stale = 0;
            } else if (++stale >= STALE_ROUNDS) {
                break;  // the negotiation stopped paying off
            }
            ctx.reg = std::move(soft_state);  // negotiation goes on from the soft state
            failed = std::move(soft_failed);
            for (const auto& [net, k] : conflicts) failed[net];
            pres *= 1.6;
        }
        ctx.reg = std::move(best_reg);
        failed = std::move(best_failed);
    }
    // 3b) targeted rip-up: for each net still open, rip the nets in the way it would take
    // if it could push through, route it, then reroute them. A change is kept only when it
    // leaves fewer connections open. A pour net keeps its stitches and routes just its open
    // connections; it is never ripped for another net.
    auto targeted_ripup = [&]() {
        for (int pass = 0; pass < ripup_passes && !failed.empty() && !ctx.dl.expired(); ++pass) {
            bool improved = false;
            std::vector<std::string> open_nets;
            for (const auto& [net, f] : failed)
                if (!fixed.count(net)) open_nets.push_back(net);
            for (const auto& net : open_nets) {
                if (ctx.dl.expired()) break;
                if (!failed.count(net)) continue;
                const bool pour = pours.count(net) > 0;
                std::vector<Air> open_airs;
                for (const auto& [a, why] : failed[net]) open_airs.push_back(a);
                const auto& airs = pour ? open_airs : all_by_net[net];
                const size_t before = unrouted(failed);
                Registry saved = ctx.reg;
                auto saved_failed = failed;
                if (!pour) ctx.reg.pop(net);
                Registry pushed_from = ctx.reg;
                route_net_best(ctx, net, airs, power_width, true, 20.0, maps);
                auto victims = conflicting_nets(ctx, net);
                ctx.reg = std::move(pushed_from);
                bool untouchable = false;
                for (const auto& v : victims)
                    untouchable = untouchable || fixed.count(v) || pours.count(v);
                if (untouchable || victims.empty()) {
                    ctx.reg = std::move(saved);
                    continue;
                }
                ++iterations;
                for (const auto& v : victims) ctx.reg.pop(v);
                auto reroute = [&](const std::string& n, const std::vector<Air>& a) {
                    auto f = route_net_best(ctx, n, a, power_width, false, 0.0, maps);
                    failed.erase(n);
                    if (!f.empty()) failed[n] = std::move(f);
                };
                reroute(net, airs);
                std::stable_sort(victims.begin(), victims.end(),
                                 [&](const std::string& a, const std::string& b) {
                                     return span[a] < span[b];
                                 });
                for (const auto& v : victims) reroute(v, all_by_net[v]);
                if (unrouted(failed) < before) {
                    improved = true;
                } else {
                    ctx.reg = std::move(saved);
                    failed = std::move(saved_failed);
                }
            }
            if (!improved) break;
        }
    };
    targeted_ripup();

    // 4) pour nets: stitch their pads to the pour, then route what the pour cannot reach
    int stitches = 0;
    json routed_board = with_routing(board, ctx.reg);
    const bool has_zones = routed_board.contains("zones") && routed_board["zones"].is_array() &&
                           !routed_board["zones"].empty();
    if (has_zones) routed_board = fill_zones(routed_board);
    auto stitch_pours = [&]() {
        for (int round = 0; round < STITCH_ROUNDS && !ctx.dl.expired(); ++round) {
            std::map<std::string, std::vector<Air>> open;
            for (const auto& a : ratsnest(routed_board))
                if (pours.count(a["net"].get<std::string>()))
                    open[a["net"].get<std::string>()].push_back(air_of(a));
            if (open.empty()) break;
            const bool last = round + 1 == STITCH_ROUNDS;
            int placed = 0;
            for (const auto& [net, airs] : open) {
                if (!last) {
                    placed += stitch_to_pour(ctx, net, routed_board, airs, stitch_width(ctx, net, airs));
                } else {
                    auto f = route_net_best(ctx, net, airs, power_width, false, 0.0, maps);
                    if (!f.empty()) failed[net] = std::move(f);
                }
            }
            stitches += placed;
            routed_board = fill_zones(with_routing(board, ctx.reg));
            if (!last && placed == 0) round = STITCH_ROUNDS - 2;  // straight to routing
        }
    };
    if (!pours.empty()) stitch_pours();
    if (!pours.empty() && !failed.empty() && !ctx.dl.expired()) {
        targeted_ripup();
        routed_board = with_routing(board, ctx.reg);
        if (has_zones) routed_board = fill_zones(routed_board);
    }

    // 4b) a pour on an inner signal layer that the tracks still cut into islands, while its
    // net has connections open (#439): reroute the nets with tracks in it at a much higher
    // pour cost, each keeping its old route unless the new one connects as much and runs less
    // in the pour, then stitch the pour nets again. A round is kept only when fewer
    // connections are left open (or as many, with fewer islands); the next one triples the cost.
    if (!ctx.pour_names.empty() && !pours.empty() && has_zones) {
        const int N = grid.cells();
        // the pours on open-pour layers that fill into more than one island while their net
        // has connections open, as (layer, owner index); and all their islands
        auto split_pours = [&](const json& filled, const json& airs) {
            std::set<std::string> open_set;
            for (const auto& a : airs) open_set.insert(a["net"].get<std::string>());
            std::set<std::pair<int, short>> out_split;
            int islands = 0;
            for (const auto& z : filled["zones"]) {
                if (!z.contains("net") || !z["net"].is_string() || !z.contains("filled_polys")) continue;
                const std::string zn = z["net"].get<std::string>();
                const int li = grid.layer_index(z.value("layer", std::string()));
                const auto it = std::find(ctx.pour_names.begin(), ctx.pour_names.end(), zn);
                if (li < 0 || ctx.pour_owner[li].empty() || it == ctx.pour_names.end()) continue;
                const int n = (int)z["filled_polys"].size();
                islands += n;
                if (n > 1 && open_set.count(zn))
                    out_split.insert({li, (short)(it - ctx.pour_names.begin())});
            }
            return std::make_pair(out_split, islands);
        };
        json repair = json::array();
        json airs_now = ratsnest(routed_board);
        double factor = POUR_REPAIR_FACTOR;
        for (int round = 0; round < POUR_REPAIR_ROUNDS && !ctx.dl.expired(); ++round, factor *= 3.0) {
            const auto split_now = split_pours(routed_board, airs_now);
            const auto& split = split_now.first;
            if (split.empty()) break;
            // cells of `c` inside a split pour of another net
            auto in_split = [&](const NetCopper& c) {
                int n = 0;
                for (int node : c.cells) {
                    const int li = node / N;
                    const short o = ctx.pour_owner[li].empty() ? -1 : ctx.pour_owner[li][node % N];
                    if (o >= 0) n += (int)split.count({li, o});
                }
                return n;
            };
            std::vector<std::pair<int, std::string>> cutters;  // -(cells in a split pour), net
            for (const auto& [net, c] : ctx.reg.nets)
                if (!pours.count(net) && !fixed.count(net))
                    if (const int n = in_split(*c)) cutters.push_back({-n, net});
            if (cutters.empty()) break;
            std::sort(cutters.begin(), cutters.end());
            const double t0 = ctx.dl.elapsed();
            const Registry saved = ctx.reg;
            const auto saved_failed = failed;
            const int saved_stitches = stitches;
            const json saved_board = routed_board;
            const double cost = ctx.pour_cost;
            ctx.pour_cost = cost * factor;
            int moved = 0;
            for (const auto& [neg, net] : cutters) {
                if (ctx.dl.expired()) break;
                const std::shared_ptr<NetCopper> old = ctx.reg.nets[net];
                const size_t open_before = failed.count(net) ? failed[net].size() : 0;
                ctx.reg.pop(net);
                auto f = route_net_best(ctx, net, all_by_net[net], power_width, false, 0.0, maps);
                auto now = ctx.reg.nets.find(net);
                if (f.size() <= open_before && now != ctx.reg.nets.end() &&
                    in_split(*now->second) < -neg) {
                    ++moved;
                    failed.erase(net);
                    if (!f.empty()) failed[net] = std::move(f);
                } else {
                    ctx.reg.nets[net] = old;
                }
            }
            ctx.pour_cost = cost;
            json airs_after = airs_now;
            if (moved > 0) {
                // stitch the pour nets again, onto the pours as they fill now
                for (const auto& pn : pours) {
                    ctx.reg.nets.erase(pn);
                    failed.erase(pn);
                }
                routed_board = fill_zones(with_routing(board, ctx.reg));
                stitches = 0;
                stitch_pours();
                airs_after = ratsnest(routed_board);
            }
            const int islands_after = split_pours(routed_board, airs_after).second;
            const bool keep = moved > 0 && (airs_after.size() < airs_now.size() ||
                                            (airs_after.size() == airs_now.size() &&
                                             islands_after < split_now.second));
            repair.push_back({{"nets_in_pour", (int)cutters.size()},
                              {"nets_rerouted", moved},
                              {"kept", keep},
                              {"airwires", json::array({(int)airs_now.size(), (int)airs_after.size()})},
                              {"islands", json::array({split_now.second, islands_after})},
                              {"seconds", py_round_n(ctx.dl.elapsed() - t0, 1)}});
            if (!keep) {
                ctx.reg = saved;
                failed = saved_failed;
                stitches = saved_stitches;
                routed_board = saved_board;
                break;
            }
            airs_now = std::move(airs_after);
        }
        if (!repair.empty()) out["report"]["pour_repair"] = repair;
    }
    out["report"]["pour_stitches"] = stitches;
    out["report"]["ripup_iterations"] = iterations;

    // 5) what is still open gets one more try on a grid twice as fine, with everything routed
    // so far held as board copper: it can thread between tracks where the coarse grid cannot.
    // A net that stays open keeps the reason the coarse pass found.
    json fine_tracks = json::array(), fine_vias = json::array();
    const auto crowded = crowded_pads(grid);
    json fine_nets = json::array();  // a net whose pad sits on another net's copper stays out
    for (const auto& [net, f] : failed)
        if (!crowded.count(net)) fine_nets.push_back(net);
    if (!fine_nets.empty() && opts.value("fine_pass", true) &&
        grid.pitch >= 2.0 * MIN_FINE_PITCH && !ctx.dl.expired()) {
        json fine_opts = opts;
        fine_opts["only_nets"] = fine_nets;
        fine_opts["pitch"] = grid.pitch / 2.0;
        fine_opts["max_grid_cells"] = 4.0 * (double)grid.cells() + 64.0;
        fine_opts["fine_pass"] = false;
        fine_opts["no_auto_diff"] = true;
        fine_opts.erase("diff_pairs");
        fine_opts["stitch_pours"] = false;
        fine_opts["ripup_passes"] = 0;
        if (budget_s > 0) fine_opts["time_budget_s"] = std::max(0.05, budget_s - ctx.dl.elapsed());
        json base = with_routing(board, ctx.reg);
        if (has_zones) base = fill_zones(base);
        const json fine = autoroute(base, fine_opts);
        fine_tracks = fine["tracks"];
        fine_vias = fine["vias"];
        if (fine["report"].value("timed_out", false)) ctx.dl.hit = true;
        if (!fine_tracks.empty() || !fine_vias.empty()) {
            json all = with_routing(board, ctx.reg);
            for (const auto& t : fine_tracks) all["tracks"].push_back(t);
            for (const auto& v : fine_vias) all["vias"].push_back(v);
            routed_board = has_zones ? fill_zones(all) : all;
        }
    }

    // why each failed connection failed: would it route on a board with nothing else routed
    // (no other net's tracks, vias or pour stitches)? Only that test may say "blocked"; a
    // route that found no way past other nets' copper is congested. The test has a budget of
    // its own, so a run that used up time_budget_s still checks before it blames placement
    // (#431); a connection it has no time left to test is reported congested.
    {
        const bool was_hit = ctx.dl.hit;
        Deadline routed_dl = ctx.dl;
        ctx.dl = Deadline{};
        ctx.dl.set(std::clamp(budget_s > 0 ? 0.15 * budget_s : 30.0, 5.0, 30.0));
        Registry saved = std::move(ctx.reg);
        ctx.reg = Registry{};
        ctx.reg.n_cu = saved.n_cu;
        ctx.reg.layers = saved.layers;
        for (auto& [net, f] : failed) {
            const RouteOpts ro{rules.of(net).width};
            std::optional<NetMaps> alone_maps;  // the same for all of the net's connections
            for (auto& [a, why] : f) {
                if (why != Fail::blocked && why != Fail::no_terminal) continue;
                if (ctx.dl.expired()) {
                    if (why == Fail::blocked) why = Fail::congested;
                    continue;
                }
                Geometry g;
                if (!alone_maps) net_maps(ctx, net, ro, alone_maps.emplace());
                const Fail alone = connect(ctx, net, a.p1, a.p2, {}, {}, ro, *alone_maps, g);
                why = alone == Fail::none || alone == Fail::time_budget ? Fail::congested : alone;
            }
        }
        ctx.reg = std::move(saved);
        ctx.dl = routed_dl;
        ctx.dl.hit = was_hit;
    }

    std::vector<json> out_tracks = ctx.reg.all_tracks();
    std::vector<json> out_vias = ctx.reg.all_vias();
    for (const auto& t : fine_tracks) out_tracks.push_back(t);
    for (const auto& v : fine_vias) out_vias.push_back(v);
    // The grid model can still be wrong about a pad shape or a corner, and a route KiCad's DRC
    // calls a short is worse than no route (#376): check the result as DRC does, and take out
    // the new copper of a net it puts too close to another's. That net is reported failed.
    std::map<std::string, std::string> drc_dropped;  // net -> why
    std::map<std::string, std::pair<int, int>> drc_items;  // net -> (items taken out, new items)
    if (only.empty() && opts.value("drc_check", true) && (!out_tracks.empty() || !out_vias.empty())) {
        const std::set<std::string> copper_rules = {"clearance", "hole_to_hole", "edge_clearance",
                                                    "keepout", "zone_clearance"};
        std::map<std::string, std::string> new_net;  // new item id -> net
        std::map<std::string, double> net_len;
        for (const auto& t : out_tracks) {
            const std::string n = t.value("net", std::string());
            new_net[t.value("id", std::string())] = n;
            net_len[n] += std::hypot(getf(t["p2"][0]) - getf(t["p1"][0]),
                                     getf(t["p2"][1]) - getf(t["p1"][1]));
        }
        for (const auto& v : out_vias) new_net[v.value("id", std::string())] = v.value("net", std::string());
        for (const auto& [id, n] : new_net) ++drc_items[n].second;
        for (int pass = 0; pass < 3; ++pass) {
            json check = board;
            for (const char* k : {"tracks", "vias"})
                if (!check.contains(k) || !check[k].is_array()) check[k] = json::array();
            for (const auto& t : out_tracks) check["tracks"].push_back(t);
            for (const auto& v : out_vias) check["vias"].push_back(v);
            if (has_zones) check = fill_zones(check);
            // The new copper joined to an item: the branch it is part of, up to the pads,
            // pours and old copper it lands on. Only that branch is given up (#436: one bad
            // stitch took out all 102 pads' stitches of a plane net).
            using Ends = std::vector<std::pair<Point, std::string>>;  // point, layer ("" = all)
            std::map<std::string, std::map<std::string, Ends>> ends_by_net;  // net -> id -> ends
            for (const auto& t : out_tracks) {
                Ends& e = ends_by_net[t.value("net", std::string())][t.value("id", std::string())];
                for (const char* k : {"p1", "p2"})
                    e.push_back({{getf(t[k][0]), getf(t[k][1])}, t.value("layer", std::string())});
            }
            for (const auto& v : out_vias)
                ends_by_net[v.value("net", std::string())][v.value("id", std::string())].push_back(
                    {{getf(v["at"][0]), getf(v["at"][1])}, ""});
            auto branch_of = [&](const std::string& start) {
                std::set<std::string> out_ids{start};
                std::vector<std::string> todo{start};
                const auto& mine = ends_by_net[new_net[start]];
                while (!todo.empty()) {
                    const Ends& here = mine.at(todo.back());
                    todo.pop_back();
                    for (const auto& [id, ends] : mine) {
                        if (out_ids.count(id)) continue;
                        bool touch = false;
                        for (const auto& [p, l] : here)
                            for (const auto& [q, m] : ends)
                                touch = touch || (dist(p, q) < 1e-4 && (l.empty() || m.empty() || l == m));
                        if (touch) {
                            out_ids.insert(id);
                            todo.push_back(id);
                        }
                    }
                }
                return out_ids;
            };
            std::set<std::string> drop;  // item ids
            for (const auto& v : run_drc(check)) {
                const std::string rule = v.value("rule", std::string());
                if (!copper_rules.count(rule) || v.value("severity", std::string()) != "error")
                    continue;
                std::string worst;  // the new item to give up: the one whose net has less new copper
                for (const auto& id : v.value("items", json::array())) {
                    const std::string sid = id.is_string() ? id.get<std::string>() : "";
                    auto it = new_net.find(sid);
                    if (it == new_net.end()) continue;
                    if (drop.count(sid)) {
                        worst.clear();
                        break;  // already given up
                    }
                    if (worst.empty() || net_len[it->second] < net_len[new_net[worst]]) worst = sid;
                }
                if (worst.empty()) continue;  // only old copper, or already dropped
                for (const auto& id : branch_of(worst)) drop.insert(id);
                drc_dropped.emplace(new_net[worst], rule + ": " + v.value("message", std::string()));
            }
            if (drop.empty()) break;
            for (const auto& id : drop) ++drc_items[new_net[id]].first;
            auto gone = [&](const json& item) { return drop.count(item.value("id", std::string())) > 0; };
            out_tracks.erase(std::remove_if(out_tracks.begin(), out_tracks.end(), gone), out_tracks.end());
            out_vias.erase(std::remove_if(out_vias.begin(), out_vias.end(), gone), out_vias.end());
        }
        if (!drc_dropped.empty()) {
            json all = board;
            for (const char* k : {"tracks", "vias"})
                if (!all.contains(k) || !all[k].is_array()) all[k] = json::array();
            for (const auto& t : out_tracks) all["tracks"].push_back(t);
            for (const auto& v : out_vias) all["vias"].push_back(v);
            routed_board = has_zones ? fill_zones(all) : all;
        }
    }
    {
        json removed = json::array();
        for (const auto& [net, why] : drc_dropped) removed.push_back(net);
        out["report"]["drc_removed"] = removed;
    }
    const json after = ratsnest(routed_board);
    out["report"]["airwires_after"] = (int)after.size();
    if (has_zones) out["report"]["pour_islands"] = pour_islands(routed_board, after);

    if (out_tracks.empty()) {
        out["report"]["length_mm"] = 0;
    } else {
        double length = 0.0;
        for (const auto& t : out_tracks)
            length += std::hypot(getf(t["p2"][0]) - getf(t["p1"][0]),
                                 getf(t["p2"][1]) - getf(t["p1"][1]));
        out["report"]["length_mm"] = round4(length);
    }
    out["report"]["vias"] = (int)out_vias.size();

    std::map<std::string, int> open_count;
    for (const auto& a : after)
        if (!skip.count(a["net"].get<std::string>())) ++open_count[a["net"].get<std::string>()];
    out["report"]["skipped"] = json(std::vector<std::string>(skip.begin(), skip.end()));
    std::vector<std::string> routed_nets;
    for (const auto& [net, airs] : all_by_net)
        if (!open_count.count(net)) routed_nets.push_back(net);
    out["report"]["routed"] = routed_nets;
    json failed_names = json::array();
    json detail = json::array();
    for (const auto& [net, n] : open_count) {
        failed_names.push_back(net);
        Fail why = ctx.dl.hit ? Fail::time_budget : Fail::congested;
        auto it = failed.find(net);
        if (it != failed.end() && !it->second.empty() && it->second.front().second != Fail::none)
            why = it->second.front().second;
        json d = {{"net", net}, {"airwires", n}, {"code", fail_code(why)},
                  {"reason", fail_reason(why)}};
        if (auto dit = drc_dropped.find(net); dit != drc_dropped.end()) {
            d["code"] = "drc";
            const auto [cut, made] = drc_items[net];
            d["reason"] = cut < made ? std::to_string(cut) + " of its " + std::to_string(made) +
                                           " new tracks and vias broke a design rule, so that branch "
                                           "was taken out and the rest kept (" + dit->second + ")"
                                     : "its route broke a design rule, so it was taken out (" +
                                           dit->second + ")";
        }
        auto cit = crowded.find(net);
        if (cit != crowded.end() && why != Fail::time_budget) {
            // placement, not routing: a pad of this net is closer to another net's copper
            // than the clearance allows, so no route can be legal there
            d["code"] = "placement";
            d["reason"] = cit->second;
        }
        detail.push_back(d);
    }
    out["report"]["failed"] = failed_names;
    out["report"]["failed_detail"] = detail;
    json power = json::object();
    for (const auto& [net, c] : ctx.reg.nets) {
        if (!rules.of(net).power || c->tracks.empty()) continue;
        double w = 0.0;
        for (const auto& t : c->tracks) w = std::max(w, getf(t["width"]));
        power[net] = round4(w);
    }
    out["report"]["power_nets"] = power;
    // stubs that left a pad narrower than the net's width (#433), for DFM and current checks
    json necks = json::array();
    for (const auto& t : out_tracks) {
        const std::string n = t.value("net", std::string());
        const double w = getf(t["width"]);
        if (w >= rules.of(n).width - 1e-6) continue;
        necks.push_back({{"net", n}, {"layer", t.value("layer", std::string())},
                         {"width", round4(w)}, {"net_width", round4(rules.of(n).width)},
                         {"at", t["p1"]},
                         {"length", round4(std::hypot(getf(t["p2"][0]) - getf(t["p1"][0]),
                                                      getf(t["p2"][1]) - getf(t["p1"][1])))}});
    }
    out["report"]["neckdowns"] = necks;
    // the width each net class of its own was routed at (#431: class widths were invisible)
    json class_widths = json::object();
    if (board.contains("nets") && board["nets"].is_array())
        for (const auto& n : board["nets"]) {
            if (!n.is_object()) continue;
            const std::string name = n.value("name", std::string());
            const std::string cls = n.value("class", std::string());
            auto it = ctx.reg.nets.find(name);
            if (cls.empty() || cls == "default" || it == ctx.reg.nets.end()) continue;
            for (const auto& t : it->second->tracks)
                class_widths[cls] = std::max(class_widths.value(cls, 0.0), round4(getf(t["width"])));
        }
    out["report"]["class_widths"] = class_widths;
    out["report"]["elapsed_s"] = py_round_n(ctx.dl.elapsed(), 2);
    out["report"]["timed_out"] = ctx.dl.hit;

    out["tracks"] = out_tracks;
    out["vias"] = out_vias;
    return out;
}

json route_diff_pair(const json& board, const std::string& net_p, const std::string& net_n,
                     const json& opts_in) {
    json opts = opts_in.is_object() ? opts_in : json::object();
    json out = {{"tracks", json::array()}, {"vias", json::array()}, {"report", json::object()}};
    FloorGuard floor_guard(opts);
    if (!schema::is_board(board)) return out;
    Rules rules(board);
    Grid grid(board, rules, grid_pitch(board, opts));
    Ctx ctx(board, rules, grid, opts.contains("via_cost") ? getf(opts["via_cost"]) : VIA_COST,
            opts.contains("bend_cost") ? getf(opts["bend_cost"]) : BEND_COST);
    ctx.dl.set(opts.contains("time_budget_s") ? getf(opts["time_budget_s"])
                                              : DEFAULT_TIME_BUDGET_S);
    std::vector<Air> airwires;
    for (const auto& a : ratsnest(board)) airwires.push_back(air_of(a));
    std::set<size_t> used;
    json stats = route_diff_pair_into(ctx, airwires, net_p, net_n, opts, used);
    out["tracks"] = ctx.reg.all_tracks();
    out["vias"] = ctx.reg.all_vias();
    out["report"] = stats;
    return out;
}

}  // namespace chudware::ecad
