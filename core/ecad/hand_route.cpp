// Single-connection hand router — see hand_route.h.

#include "ecad/hand_route.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ecad/drc.h"
#include "ecad/ops.h"
#include "ecad/schema.h"

namespace chudware::ecad {

using nlohmann::json;

namespace {

using Point = std::pair<double, double>;

constexpr double kTol = 1e-6;
constexpr float kFree = std::numeric_limits<float>::infinity();
constexpr float kOutside = -std::numeric_limits<float>::infinity();
// Grid nodes (cells x copper layers) the search may use; the pitch coarsens to stay inside it.
constexpr double kMaxGridNodes = 3.0e6;

double num(const json& v, double fallback = 0.0) {
    return v.is_number() ? v.get<double>() : fallback;
}

Point xy(const json& v) {
    return (v.is_array() && v.size() >= 2) ? Point{num(v[0]), num(v[1])} : Point{0.0, 0.0};
}

double round6(double v) { return std::round(v * 1e6) / 1e6; }

std::string mm(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.3f", v);
    return buf;
}

struct Box {
    double x0, y0, x1, y1;
};

Box shape_box(const Shape& s) {
    if (s.kind == "seg")
        return {std::min(s.p1.first, s.p2.first) - s.margin,
                std::min(s.p1.second, s.p2.second) - s.margin,
                std::max(s.p1.first, s.p2.first) + s.margin,
                std::max(s.p1.second, s.p2.second) + s.margin};
    if (s.kind == "circle")
        return {s.center.first - s.margin, s.center.second - s.margin,
                s.center.first + s.margin, s.center.second + s.margin};
    return {s.center.first - s.half.first, s.center.second - s.half.second,
            s.center.first + s.half.first, s.center.second + s.half.second};
}

bool boxes_meet(const Box& a, const Box& b, double reach) {
    return a.x0 - reach <= b.x1 && b.x0 - reach <= a.x1 && a.y0 - reach <= b.y1 &&
           b.y0 - reach <= a.y1;
}

Shape point_probe(const Point& p) {
    Shape s;
    s.kind = "circle";
    s.center = p;
    s.margin = 0.0;
    return s;
}

Shape seg_shape(const Point& a, const Point& b, double half_width, const std::string& layer) {
    Shape s;
    s.kind = "seg";
    s.p1 = a;
    s.p2 = b;
    s.margin = half_width;
    s.layers = {layer};
    s.loc = {(a.first + b.first) / 2.0, (a.second + b.second) / 2.0};
    return s;
}

struct Obstacle {
    Shape shape;
    double required;
    Box box;
};

struct Hole {
    Point at;
    double radius;
    std::string id;
};

struct ItemInfo {
    std::string kind;
    std::string description;
};

struct Endpoint {
    Point at;
    std::set<std::string> layers;
    Shape shape;
    std::string name;
};

struct Run {
    std::string layer;
    std::vector<Point> points;
};

class Router {
  public:
    Router(const json& board, const json& request) : board_(board), request_(request) {
        n_cu_ = board.contains("stackup") && board["stackup"].is_object() &&
                        board["stackup"].contains("copper_layers") &&
                        board["stackup"]["copper_layers"].is_number_integer()
                    ? board["stackup"]["copper_layers"].get<int>()
                    : 2;
        cu_ = schema::copper_layer_ids(n_cu_);
        net_ = request.value("net", json());
        width_ = num(request.value("width", json(0.0)));
        if (!(width_ > 0.0)) throw OpError("invalid_op", "route: width must be positive");
        half_w_ = width_ / 2.0;
        allow_vias_ = request.value("allow_vias", true) && cu_.size() > 1;
        const json rules = board.value("rules", json::object());
        edge_clear_ = std::max(0.0, num(rules.value("edge_clearance", json(0.0))));
        hole_to_hole_ = std::max(0.0, num(rules.value("hole_to_hole_min", json(0.25))));
        // The via the pcb_add_via op will create: the default class's size, as the op does.
        const json classes = board.value("net_classes", json::object());
        const json dflt = classes.is_object() && classes.contains("default") &&
                                  classes["default"].is_object()
                              ? classes["default"]
                              : json::object();
        via_drill_ = num(dflt.value("via_drill", json(0.4)), 0.4);
        via_diameter_ = num(dflt.value("via_diameter", json(0.8)), 0.8);

        start_layer_ = request.value("layer", cu_.front());
        end_layer_ = request.value("to_layer", std::string());
        if (std::find(cu_.begin(), cu_.end(), start_layer_) == cu_.end())
            throw OpError("invalid_op", "route: layer '" + start_layer_ + "' is not a copper layer");
        if (!end_layer_.empty() && std::find(cu_.begin(), cu_.end(), end_layer_) == cu_.end())
            throw OpError("invalid_op", "route: to_layer '" + end_layer_ + "' is not a copper layer");

        from_ = endpoint(request.value("from", json::object()), "from");
        to_ = endpoint(request.value("to", json::object()), "to");
        collect_obstacles();
    }

    json run() {
        const bool fixed_via = request_.contains("via_at") && request_["via_at"].is_array();
        if (fixed_via) return manual();

        // A straight track that already clears everything is the most natural hand route.
        const std::string straight_end = end_layer_.empty() ? start_layer_ : end_layer_;
        if (straight_end == start_layer_ && to_.layers.count(start_layer_)) {
            json blockers = track_conflicts(from_.at, to_.at, start_layer_);
            if (blockers.empty()) {
                Run run{start_layer_, {from_.at, to_.at}};
                return success("straight", {run});
            }
        }
        return search();
    }

  private:
    const json& board_;
    const json& request_;
    int n_cu_ = 2;
    std::vector<std::string> cu_;
    json net_;
    double width_ = 0.25, half_w_ = 0.125;
    bool allow_vias_ = true;
    double edge_clear_ = 0.0, hole_to_hole_ = 0.25;
    double via_drill_ = 0.4, via_diameter_ = 0.8;
    std::string start_layer_, end_layer_;
    Endpoint from_, to_;
    std::vector<Obstacle> obstacles_;
    std::vector<Shape> edges_;
    std::vector<Hole> holes_;
    std::map<std::string, ItemInfo> items_;

    // search grid
    double gx0_ = 0, gy0_ = 0, pitch_ = 0.05;
    int nx_ = 0, ny_ = 0;
    std::vector<float> slack_;      // per layer x cell: clearance to spare for a centre line
    std::vector<uint8_t> own_;      // cell inside an endpoint pad on that layer
    std::vector<uint8_t> drilled_;  // a via here would be too close to a drilled hole

    Endpoint endpoint(const json& ref, const char* which) {
        const std::string fp_id = ref.value("footprint", std::string());
        const std::string pad_id = ref.value("pad", std::string());
        for (const auto& fp : board_.value("footprints", json::array())) {
            if (fp.value("id", std::string()) != fp_id) continue;
            for (const auto& pad : fp.value("pads", json::array())) {
                if (pad.value("id", std::string()) != pad_id) continue;
                Endpoint e;
                e.at = schema::pad_world(fp, pad);
                e.layers = schema::pad_copper_layers(pad, n_cu_);
                e.name = fp.value("ref", fp_id) + "." + pad.value("number", pad_id);
                // The pad's own copper shape, as DRC normalises it.
                json one = fp;
                one["pads"] = json::array({pad});
                const json mini{{"footprints", json::array({one})},
                                {"stackup", board_.value("stackup", json::object())}};
                for (const Shape& s : copper_shapes(mini)) e.shape = s;
                if (e.shape.kind.empty()) e.shape = point_probe(e.at);
                return e;
            }
        }
        throw OpError("invalid_op", std::string("route: ") + which + " pad not found",
                      {{"footprint", fp_id}, {"pad", pad_id}});
    }

    void collect_obstacles() {
        for (const auto& fp : board_.value("footprints", json::array())) {
            const std::string ref = fp.value("ref", fp.value("id", std::string()));
            for (const auto& pad : fp.value("pads", json::array()))
                items_[pad.value("id", std::string())] = {
                    "pad", ref + " pad " + pad.value("number", std::string("?"))};
        }
        for (const auto& t : board_.value("tracks", json::array()))
            items_[t.value("id", std::string())] = {
                "track", "track " + t.value("id", std::string()) + " on " +
                             t.value("layer", std::string("?"))};
        for (const auto& v : board_.value("vias", json::array()))
            items_[v.value("id", std::string())] = {"via", "via " + v.value("id", std::string())};

        std::map<std::string, double> required_by_net;
        for (Shape& s : copper_shapes(board_)) {
            if (same_net(s.net, net_)) continue;
            const std::string key = s.net.dump();
            auto it = required_by_net.find(key);
            if (it == required_by_net.end())
                it = required_by_net.emplace(key, net_clearance(board_, net_, s.net)).first;
            Obstacle o{std::move(s), it->second, {}};
            o.box = shape_box(o.shape);
            obstacles_.push_back(std::move(o));
        }
        for (const auto& [a, b] : outline_segments(board_)) {
            Shape e;
            e.kind = "seg";
            e.p1 = a;
            e.p2 = b;
            e.margin = 0.0;
            edges_.push_back(e);
        }
        for (const auto& v : board_.value("vias", json::array()))
            if (num(v.value("drill", json(0.0))) > 0)
                holes_.push_back({xy(v.value("at", json())), num(v["drill"]) / 2.0,
                                  v.value("id", std::string())});
        for (const auto& fp : board_.value("footprints", json::array()))
            for (const auto& pad : fp.value("pads", json::array())) {
                const json drill = pad.value("drill", json());
                const double d = drill.is_object() ? num(drill.value("diameter", json(0.0)))
                                                   : num(drill);
                if (d > 0)
                    holes_.push_back({schema::pad_world(fp, pad), d / 2.0,
                                      pad.value("id", std::string())});
            }
    }

    bool inside_outline(const Point& p) const {
        if (edges_.empty()) return true;
        bool inside = false;
        for (const Shape& e : edges_) {
            const Point& a = e.p1;
            const Point& b = e.p2;
            if ((a.second > p.second) != (b.second > p.second)) {
                const double x = a.first + (p.second - a.second) * (b.first - a.first) /
                                               (b.second - a.second);
                if (p.first < x) inside = !inside;
            }
        }
        return inside;
    }

    json blocker(const std::string& item, const json& net, const std::string& layer,
                 const Point& at, double gap, double required) const {
        auto it = items_.find(item);
        const std::string kind = it != items_.end() ? it->second.kind : item;
        std::string description = it != items_.end() ? it->second.description : item;
        if (net.is_string() && !net.get<std::string>().empty())
            description += " (net " + net.get<std::string>() + ")";
        return json{{"item", item}, {"kind", kind}, {"description", description},
                    {"net", net}, {"layer", layer},
                    {"at", json::array({round6(at.first), round6(at.second)})},
                    {"gap", round6(gap)}, {"required", round6(required)}};
    }

    // Everything a candidate copper shape on `layers` comes too close to.
    json conflicts(const Shape& cand, const std::set<std::string>& layers) const {
        json out = json::array();
        const Box box = shape_box(cand);
        for (const Obstacle& o : obstacles_) {
            std::string layer;
            for (const auto& l : layers)
                if (o.shape.layers.count(l)) {
                    layer = l;
                    break;
                }
            if (layer.empty() || !boxes_meet(box, o.box, o.required + kTol)) continue;
            const double gap = shape_gap(cand, o.shape);
            if (gap < o.required - kTol)
                out.push_back(blocker(o.shape.item_id, o.shape.net, layer, o.shape.loc, gap,
                                      o.required));
        }
        double edge_gap = std::numeric_limits<double>::infinity();
        Point edge_at{0, 0};
        for (const Shape& e : edges_) {
            const double gap = shape_gap(cand, e);
            if (gap < edge_gap) {
                edge_gap = gap;
                edge_at = e.loc.first == 0 && e.loc.second == 0
                              ? Point{(e.p1.first + e.p2.first) / 2, (e.p1.second + e.p2.second) / 2}
                              : e.loc;
            }
        }
        const std::string first_layer = layers.empty() ? std::string() : *layers.begin();
        if (edge_gap < edge_clear_ - kTol)
            out.push_back(json{{"item", "board_edge"}, {"kind", "board_edge"},
                               {"description", "the board edge (Edge.Cuts)"}, {"net", nullptr},
                               {"layer", first_layer},
                               {"at", json::array({round6(edge_at.first), round6(edge_at.second)})},
                               {"gap", round6(std::max(edge_gap, 0.0))},
                               {"required", round6(edge_clear_)}});
        const Point probe = cand.kind == "seg" ? cand.loc : cand.center;
        if (!inside_outline(probe))
            out.push_back(json{{"item", "outside_board"}, {"kind", "board_edge"},
                               {"description", "outside the board outline"}, {"net", nullptr},
                               {"layer", first_layer},
                               {"at", json::array({round6(probe.first), round6(probe.second)})},
                               {"gap", 0.0}, {"required", round6(edge_clear_)}});
        return out;
    }

    json track_conflicts(const Point& a, const Point& b, const std::string& layer) const {
        return conflicts(seg_shape(a, b, half_w_, layer), {layer});
    }

    json via_conflicts(const Point& at) const {
        Shape v = point_probe(at);
        v.margin = via_diameter_ / 2.0;
        v.layers = std::set<std::string>(cu_.begin(), cu_.end());
        v.loc = at;
        json out = conflicts(v, v.layers);
        for (const Hole& h : holes_) {
            const double gap = std::hypot(h.at.first - at.first, h.at.second - at.second) -
                               h.radius - via_drill_ / 2.0;
            if (gap < hole_to_hole_ - kTol) {
                json b = blocker(h.id, nullptr, cu_.front(), h.at, gap, hole_to_hole_);
                b["description"] = b["description"].get<std::string>() + " drill hole";
                out.push_back(b);
            }
        }
        return out;
    }

    json verify(const std::vector<Run>& runs) const {
        json out = json::array();
        for (std::size_t r = 0; r < runs.size(); ++r) {
            const Run& run = runs[r];
            for (std::size_t i = 0; i + 1 < run.points.size(); ++i)
                for (auto& b : track_conflicts(run.points[i], run.points[i + 1], run.layer))
                    out.push_back(std::move(b));
            if (r + 1 < runs.size())
                for (auto& b : via_conflicts(run.points.back())) out.push_back(std::move(b));
        }
        return out;
    }

    static json unique_sorted(json blockers) {
        std::vector<json> list(blockers.begin(), blockers.end());
        std::stable_sort(list.begin(), list.end(), [](const json& a, const json& b) {
            return a["gap"].get<double>() - a["required"].get<double>() <
                   b["gap"].get<double>() - b["required"].get<double>();
        });
        json out = json::array();
        std::set<std::string> seen;
        for (auto& b : list)
            if (seen.insert(b["item"].get<std::string>()).second) out.push_back(std::move(b));
        return out;
    }

    json success(const std::string& mode, const std::vector<Run>& runs) const {
        json segments = json::array(), vias = json::array();
        for (std::size_t r = 0; r < runs.size(); ++r) {
            const Run& run = runs[r];
            for (std::size_t i = 0; i + 1 < run.points.size(); ++i) {
                const Point& a = run.points[i];
                const Point& b = run.points[i + 1];
                if (std::hypot(b.first - a.first, b.second - a.second) < 1e-9) continue;
                segments.push_back({{"layer", run.layer},
                                    {"p1", json::array({round6(a.first), round6(a.second)})},
                                    {"p2", json::array({round6(b.first), round6(b.second)})}});
            }
            if (r + 1 < runs.size()) {
                const Point& at = run.points.back();
                vias.push_back({{"at", json::array({round6(at.first), round6(at.second)})},
                                {"diameter", via_diameter_}, {"drill", via_drill_}});
            }
        }
        return json{{"ok", true}, {"mode", mode}, {"segments", segments}, {"vias", vias},
                    {"blockers", json::array()}, {"width", width_},
                    {"message", "routed " + from_.name + " -> " + to_.name}};
    }

    json failure(const std::string& message, json blockers) const {
        json list = unique_sorted(std::move(blockers));
        if (list.size() > 6) list.erase(list.begin() + 6, list.end());
        std::string text = message;
        if (!list.empty()) {
            text += ". Blocked by ";
            for (std::size_t i = 0; i < list.size() && i < 3; ++i) {
                if (i) text += "; ";
                const json& b = list[i];
                text += b["description"].get<std::string>() + " on " +
                        b["layer"].get<std::string>() + " at (" + mm(b["at"][0].get<double>()) +
                        ", " + mm(b["at"][1].get<double>()) + "): gap " +
                        mm(b["gap"].get<double>()) + " mm, needs " +
                        mm(b["required"].get<double>()) + " mm";
            }
        }
        return json{{"ok", false}, {"mode", "none"}, {"segments", json::array()},
                    {"vias", json::array()}, {"blockers", list}, {"width", width_},
                    {"message", text}};
    }

    json manual() {
        const Point via = xy(request_["via_at"]);
        const std::string end = end_layer_.empty() ? start_layer_ : end_layer_;
        std::vector<Run> runs{{start_layer_, {from_.at, via}}, {end, {via, to_.at}}};
        json blockers = verify(runs);
        if (!blockers.empty())
            return failure("the requested route " + from_.name + " -> via at (" + mm(via.first) +
                               ", " + mm(via.second) + ") -> " + to_.name + " breaks clearance",
                           blockers);
        json out = success("manual", runs);
        return out;
    }

    // ------------------------------------------------------------------ grid search

    std::size_t cell(int ix, int iy) const { return static_cast<std::size_t>(iy) * nx_ + ix; }
    Point center(int ix, int iy) const { return {gx0_ + ix * pitch_, gy0_ + iy * pitch_}; }
    std::pair<int, int> nearest(const Point& p) const {
        return {static_cast<int>(std::lround((p.first - gx0_) / pitch_)),
                static_cast<int>(std::lround((p.second - gy0_) / pitch_))};
    }
    int layer_index(const std::string& layer) const {
        return static_cast<int>(std::find(cu_.begin(), cu_.end(), layer) - cu_.begin());
    }

    void build_grid(const Box& window) {
        const double clearance = net_clearance(board_, net_, json("\x01"));
        double pitch = std::clamp(std::min(width_, std::max(clearance, 0.05)) / 3.0, 0.03, 0.1);
        const double area = (window.x1 - window.x0) * (window.y1 - window.y0);
        pitch = std::max(pitch, std::sqrt(area * static_cast<double>(cu_.size()) / kMaxGridNodes));
        pitch_ = pitch;
        gx0_ = window.x0;
        gy0_ = window.y0;
        nx_ = static_cast<int>(std::ceil((window.x1 - window.x0) / pitch)) + 1;
        ny_ = static_cast<int>(std::ceil((window.y1 - window.y0) / pitch)) + 1;
        const std::size_t n = static_cast<std::size_t>(nx_) * ny_;
        const std::size_t layers = cu_.size();
        slack_.assign(n * layers, kFree);
        own_.assign(n * layers, 0);
        drilled_.assign(n, 0);

        const double reach = std::max(half_w_, via_diameter_ / 2.0) + 2.0 * pitch + kTol;
        auto paint = [&](const Shape& shape, const Box& box, double required,
                         const std::set<std::string>* on_layers) {
            const int ix0 = std::max(0, static_cast<int>(std::floor((box.x0 - required - reach - gx0_) / pitch)));
            const int iy0 = std::max(0, static_cast<int>(std::floor((box.y0 - required - reach - gy0_) / pitch)));
            const int ix1 = std::min(nx_ - 1, static_cast<int>(std::ceil((box.x1 + required + reach - gx0_) / pitch)));
            const int iy1 = std::min(ny_ - 1, static_cast<int>(std::ceil((box.y1 + required + reach - gy0_) / pitch)));
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix) {
                    const float s = static_cast<float>(
                        shape_gap(point_probe(center(ix, iy)), shape) - required);
                    for (std::size_t l = 0; l < layers; ++l) {
                        if (on_layers && !on_layers->count(cu_[l])) continue;
                        float& slot = slack_[l * n + cell(ix, iy)];
                        slot = std::min(slot, s);
                    }
                }
        };
        for (const Obstacle& o : obstacles_) paint(o.shape, o.box, o.required, &o.shape.layers);
        for (const Shape& e : edges_) paint(e, shape_box(e), edge_clear_, nullptr);
        if (!edges_.empty()) {
            // Cells outside the outline (even-odd per row) are never copper.
            for (int iy = 0; iy < ny_; ++iy) {
                const double y = gy0_ + iy * pitch;
                std::vector<double> xs;
                for (const Shape& e : edges_) {
                    const Point& a = e.p1;
                    const Point& b = e.p2;
                    if ((a.second > y) != (b.second > y))
                        xs.push_back(a.first + (y - a.second) * (b.first - a.first) /
                                                   (b.second - a.second));
                }
                std::sort(xs.begin(), xs.end());
                std::size_t k = 0;
                bool inside = false;
                for (int ix = 0; ix < nx_; ++ix) {
                    const double x = gx0_ + ix * pitch;
                    while (k < xs.size() && xs[k] <= x) {
                        inside = !inside;
                        ++k;
                    }
                    if (!inside)
                        for (std::size_t l = 0; l < layers; ++l) slack_[l * n + cell(ix, iy)] = kOutside;
                }
            }
        }
        for (const Endpoint* e : {&from_, &to_}) {
            const Box box = shape_box(e->shape);
            const int ix0 = std::max(0, static_cast<int>(std::floor((box.x0 - gx0_) / pitch)));
            const int iy0 = std::max(0, static_cast<int>(std::floor((box.y0 - gy0_) / pitch)));
            const int ix1 = std::min(nx_ - 1, static_cast<int>(std::ceil((box.x1 - gx0_) / pitch)));
            const int iy1 = std::min(ny_ - 1, static_cast<int>(std::ceil((box.y1 - gy0_) / pitch)));
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix)
                    if (shape_gap(point_probe(center(ix, iy)), e->shape) <= 0.0)
                        for (std::size_t l = 0; l < layers; ++l)
                            if (e->layers.count(cu_[l])) own_[l * n + cell(ix, iy)] = 1;
        }
        const double via_r = via_drill_ / 2.0;
        for (const Hole& h : holes_) {
            const double r = h.radius + via_r + hole_to_hole_;
            const int ix0 = std::max(0, static_cast<int>(std::floor((h.at.first - r - gx0_) / pitch)));
            const int iy0 = std::max(0, static_cast<int>(std::floor((h.at.second - r - gy0_) / pitch)));
            const int ix1 = std::min(nx_ - 1, static_cast<int>(std::ceil((h.at.first + r - gx0_) / pitch)));
            const int iy1 = std::min(ny_ - 1, static_cast<int>(std::ceil((h.at.second + r - gy0_) / pitch)));
            for (int iy = iy0; iy <= iy1; ++iy)
                for (int ix = ix0; ix <= ix1; ++ix) {
                    const Point c = center(ix, iy);
                    if (std::hypot(c.first - h.at.first, c.second - h.at.second) < r)
                        drilled_[cell(ix, iy)] = 1;
                }
        }
    }

    bool track_ok(std::size_t l, std::size_t c) const {
        const std::size_t n = static_cast<std::size_t>(nx_) * ny_;
        const float s = slack_[l * n + c];
        return s >= (own_[l * n + c] ? half_w_ : half_w_ + pitch_);
    }

    bool via_ok(std::size_t c) const {
        if (drilled_[c]) return false;
        const std::size_t n = static_cast<std::size_t>(nx_) * ny_;
        for (std::size_t l = 0; l < cu_.size(); ++l)
            if (slack_[l * n + c] < via_diameter_ / 2.0) return false;
        return true;
    }

    // Line of sight on one layer, sampled densely enough that the grid margin covers it.
    bool visible(const Point& a, const Point& b, std::size_t l, std::size_t skip_a,
                 std::size_t skip_b) const {
        const double len = std::hypot(b.first - a.first, b.second - a.second);
        const int steps = std::max(1, static_cast<int>(std::ceil(len / (pitch_ / 4.0))));
        for (int i = 0; i <= steps; ++i) {
            const double t = static_cast<double>(i) / steps;
            const auto [ix, iy] = nearest({a.first + (b.first - a.first) * t,
                                           a.second + (b.second - a.second) * t});
            if (ix < 0 || iy < 0 || ix >= nx_ || iy >= ny_) return false;
            const std::size_t c = cell(ix, iy);
            if (c == skip_a || c == skip_b) continue;
            if (!track_ok(l, c)) return false;
        }
        return true;
    }

    std::vector<Run> astar(std::size_t start_cell, std::size_t goal_cell, bool& found) {
        found = false;
        const std::size_t n = static_cast<std::size_t>(nx_) * ny_;
        const std::size_t total = n * cu_.size();
        std::vector<float> g(total, std::numeric_limits<float>::infinity());
        std::vector<int32_t> parent(total, -1);
        std::vector<uint8_t> closed(total, 0);
        std::set<std::size_t> end_layers;
        for (std::size_t l = 0; l < cu_.size(); ++l)
            if ((end_layer_.empty() ? to_.layers.count(cu_[l]) > 0 : cu_[l] == end_layer_))
                end_layers.insert(l);
        const int gx = static_cast<int>(goal_cell % nx_), gy = static_cast<int>(goal_cell / nx_);
        auto heuristic = [&](std::size_t c) {
            const double dx = std::abs(static_cast<int>(c % nx_) - gx);
            const double dy = std::abs(static_cast<int>(c / nx_) - gy);
            return static_cast<float>(pitch_ * (std::max(dx, dy) + (std::sqrt(2.0) - 1.0) * std::min(dx, dy)));
        };
        const float via_cost = static_cast<float>(std::max(1.5, 20.0 * pitch_));
        using Entry = std::pair<float, std::size_t>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> open;
        const std::size_t sl = static_cast<std::size_t>(layer_index(start_layer_));
        const std::size_t start = sl * n + start_cell;
        g[start] = 0.0f;
        open.push({heuristic(start_cell), start});
        std::size_t goal = total;
        std::size_t pops = 0;
        const std::size_t pop_limit = total * 4;
        auto passable = [&](std::size_t l, std::size_t c) {
            return c == start_cell || c == goal_cell || track_ok(l, c);
        };
        while (!open.empty() && pops++ < pop_limit) {
            const auto [f, node] = open.top();
            open.pop();
            if (closed[node]) continue;
            closed[node] = 1;
            const std::size_t l = node / n, c = node % n;
            if (c == goal_cell && end_layers.count(l)) {
                goal = node;
                break;
            }
            const int ix = static_cast<int>(c % nx_), iy = static_cast<int>(c / nx_);
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    if (!dx && !dy) continue;
                    const int jx = ix + dx, jy = iy + dy;
                    if (jx < 0 || jy < 0 || jx >= nx_ || jy >= ny_) continue;
                    const std::size_t cc = cell(jx, jy);
                    const std::size_t next = l * n + cc;
                    if (closed[next] || !passable(l, cc)) continue;
                    const float ng = g[node] + static_cast<float>(pitch_ * ((dx && dy) ? std::sqrt(2.0) : 1.0));
                    if (ng < g[next]) {
                        g[next] = ng;
                        parent[next] = static_cast<int32_t>(node);
                        open.push({ng + heuristic(cc), next});
                    }
                }
            if (allow_vias_ && c != start_cell && c != goal_cell && via_ok(c)) {
                for (std::size_t l2 = 0; l2 < cu_.size(); ++l2) {
                    if (l2 == l) continue;
                    const std::size_t next = l2 * n + c;
                    if (closed[next] || !track_ok(l2, c)) continue;
                    const float ng = g[node] + via_cost;
                    if (ng < g[next]) {
                        g[next] = ng;
                        parent[next] = static_cast<int32_t>(node);
                        open.push({ng + heuristic(c), next});
                    }
                }
            }
        }
        if (goal == total) return {};
        found = true;
        std::vector<std::size_t> nodes;
        for (std::size_t at = goal;; at = static_cast<std::size_t>(parent[at])) {
            nodes.push_back(at);
            if (parent[at] < 0) break;
        }
        std::reverse(nodes.begin(), nodes.end());
        std::vector<Run> runs;
        for (std::size_t node : nodes) {
            const std::size_t l = node / n, c = node % n;
            const Point p = center(static_cast<int>(c % nx_), static_cast<int>(c / nx_));
            if (runs.empty() || runs.back().layer != cu_[l]) {
                if (!runs.empty()) runs.push_back({cu_[l], {runs.back().points.back()}});
                else runs.push_back({cu_[l], {p}});
                continue;
            }
            runs.back().points.push_back(p);
        }
        runs.front().points.front() = from_.at;
        runs.back().points.back() = to_.at;
        return runs;
    }

    static std::vector<Point> collinear_pruned(const std::vector<Point>& pts) {
        std::vector<Point> out;
        for (const Point& p : pts) {
            if (!out.empty() && std::hypot(p.first - out.back().first, p.second - out.back().second) < 1e-9)
                continue;
            while (out.size() >= 2) {
                const Point& a = out[out.size() - 2];
                const Point& b = out.back();
                const double cross = (b.first - a.first) * (p.second - a.second) -
                                     (b.second - a.second) * (p.first - a.first);
                if (std::abs(cross) > 1e-9) break;
                out.pop_back();
            }
            out.push_back(p);
        }
        return out;
    }

    std::vector<Run> smoothed(const std::vector<Run>& runs, std::size_t start_cell,
                              std::size_t goal_cell) const {
        std::vector<Run> out;
        for (const Run& run : runs) {
            const std::size_t l = static_cast<std::size_t>(layer_index(run.layer));
            const std::vector<Point>& pts = run.points;
            Run r{run.layer, {pts.front()}};
            std::size_t i = 0;
            while (i + 1 < pts.size()) {
                std::size_t j = i + 1;
                while (j + 1 < pts.size() && visible(pts[i], pts[j + 1], l, start_cell, goal_cell)) ++j;
                r.points.push_back(pts[j]);
                i = j;
            }
            r.points = collinear_pruned(r.points);
            out.push_back(std::move(r));
        }
        return out;
    }

    json search() {
        const Point a = from_.at, b = to_.at;
        const double d = std::hypot(b.first - a.first, b.second - a.second);
        Box outline{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(),
                    -std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity()};
        for (const Shape& e : edges_)
            for (const Point& p : {e.p1, e.p2}) {
                outline.x0 = std::min(outline.x0, p.first);
                outline.y0 = std::min(outline.y0, p.second);
                outline.x1 = std::max(outline.x1, p.first);
                outline.y1 = std::max(outline.y1, p.second);
            }
        const double margin = std::max(3.0, 0.5 * d);
        Box near{std::min(a.first, b.first) - margin, std::min(a.second, b.second) - margin,
                 std::max(a.first, b.first) + margin, std::max(a.second, b.second) + margin};
        std::vector<Box> windows;
        if (edges_.empty()) {
            windows.push_back(near);
        } else {
            const Box clipped{std::max(near.x0, outline.x0), std::max(near.y0, outline.y0),
                              std::min(near.x1, outline.x1), std::min(near.y1, outline.y1)};
            windows.push_back(clipped);
            if (clipped.x0 > outline.x0 || clipped.y0 > outline.y0 || clipped.x1 < outline.x1 ||
                clipped.y1 < outline.y1)
                windows.push_back(outline);
        }
        json last_blockers = json::array();
        for (const Box& window : windows) {
            build_grid(window);
            const auto [sx, sy] = nearest(a);
            const auto [tx, ty] = nearest(b);
            if (sx < 0 || sy < 0 || sx >= nx_ || sy >= ny_ || tx < 0 || ty < 0 || tx >= nx_ ||
                ty >= ny_)
                continue;
            const std::size_t start_cell = cell(sx, sy), goal_cell = cell(tx, ty);
            bool found = false;
            std::vector<Run> runs = astar(start_cell, goal_cell, found);
            if (!found) continue;
            std::vector<Run> best = smoothed(runs, start_cell, goal_cell);
            json blockers = verify(best);
            if (!blockers.empty()) {
                for (Run& run : runs) run.points = collinear_pruned(run.points);
                json raw = verify(runs);
                if (raw.empty()) {
                    best = runs;
                    blockers = raw;
                }
            }
            slack_.clear();
            slack_.shrink_to_fit();
            own_.clear();
            own_.shrink_to_fit();
            if (blockers.empty()) return success("routed", best);
            last_blockers = blockers;
            break;
        }
        slack_.clear();
        slack_.shrink_to_fit();
        own_.clear();
        own_.shrink_to_fit();
        drilled_.clear();
        drilled_.shrink_to_fit();
        // Name what stands between the pads: the straight line's conflicts on the start layer.
        json blockers = last_blockers.empty() ? track_conflicts(a, b, start_layer_) : last_blockers;
        std::string layers = start_layer_;
        if (!end_layer_.empty() && end_layer_ != start_layer_) layers += " -> " + end_layer_;
        std::string why = "no clearance-respecting path from " + from_.name + " to " + to_.name +
                          " (" + layers + (allow_vias_ ? ", vias allowed" : ", no vias") + ")";
        if (!end_layer_.empty() && !to_.layers.count(end_layer_))
            why = to_.name + " has no copper on " + end_layer_;
        return failure(why, blockers);
    }
};

}  // namespace

json route_connection(const json& board, const json& request) {
    Router router(board, request);
    return router.run();
}

}  // namespace chudware::ecad
