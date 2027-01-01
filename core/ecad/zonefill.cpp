// Copper zone fill implementation — see zonefill.h. Cell-centre sampling, even-odd PIP, DRC-shape
// clearance carving, 4-spoke thermal relief, min_width island drop, and the
// 4-connected component boundary trace with keyholed holes. Pure JSON/geometry.

#include "ecad/zonefill.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "ecad/drc.h"
#include "ecad/schema.h"
#include "util/thread_pool.h"

namespace chudware::ecad {

using nlohmann::json;

namespace {

constexpr double kPi = 3.14159265358979323846;

using Point = std::pair<double, double>;

double getf(const json& v, double dflt = 0.0) {
    return v.is_number() ? v.get<double>() : dflt;
}

int n_cu_of(const json& board) {
    int n = 2;
    if (board.contains("stackup") && board["stackup"].is_object() &&
        board["stackup"].contains("copper_layers") && board["stackup"]["copper_layers"].is_number())
        n = board["stackup"]["copper_layers"].get<int>();
    return n;
}

// even-odd point-in-polygon for a single point (mirrors _points_in_polygon scalar).
// Which of the ascending `cx` lie inside the polygons (even-odd) along the row `y`.
void fill_row(std::vector<bool>& row, const std::vector<double>& cx, double y,
              const std::vector<std::vector<Point>>& polys) {
    std::vector<double> crossings;
    for (const auto& poly : polys)
        for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
            const auto& [xi, yi] = poly[i];
            const auto& [xj, yj] = poly[j];
            if ((yi > y) != (yj > y))
                crossings.push_back((xj - xi) * (y - yi) / (yj - yi) + xi);
        }
    std::sort(crossings.begin(), crossings.end());
    size_t passed = 0;
    for (size_t c = 0; c < cx.size(); ++c) {
        while (passed < crossings.size() && !(cx[c] < crossings[passed])) ++passed;
        row[c] = (crossings.size() - passed) % 2 != 0;
    }
}

std::vector<Point> json_to_poly(const json& jp) {
    std::vector<Point> poly;
    for (const auto& p : jp) poly.push_back({getf(p[0]), getf(p[1])});
    return poly;
}

void poly_bbox(const std::vector<Point>& poly, double& minx, double& miny, double& maxx, double& maxy) {
    minx = miny = std::numeric_limits<double>::infinity();
    maxx = maxy = -std::numeric_limits<double>::infinity();
    for (const auto& p : poly) {
        minx = std::min(minx, p.first);
        miny = std::min(miny, p.second);
        maxx = std::max(maxx, p.first);
        maxy = std::max(maxy, p.second);
    }
}

// ---- copper obstacle model (reuse DRC's shape abstraction) ----

double point_to_shape_dist(double px, double py, const Shape& s) {
    return point_shape_distance(s, {px, py});
}

struct CellRange {
    int begin, end;  // half-open
};

// Search the actual cell centres instead of converting world coordinates to int:
// distant/huge bounds cannot overflow a cast, and negative origins or rounding
// of min + (i + 0.5) * res do not move a boundary cell out of the range.
CellRange cell_range(const std::vector<double>& centres, double lo, double hi, double res) {
    const CellRange all{0, static_cast<int>(centres.size())};
    if (!std::isfinite(lo) || !std::isfinite(hi) || lo > hi || !std::isfinite(res))
        return all;
    // One cell plus an arithmetic guard keeps this a broad phase only. The
    // latter also covers segment projection's ax + t * (bx - ax) cancellation.
    const double guard = res + 8.0 * std::numeric_limits<double>::epsilon() *
                                   std::max(std::abs(lo), std::abs(hi));
    lo = std::nextafter(lo - guard, -std::numeric_limits<double>::infinity());
    hi = std::nextafter(hi + guard, std::numeric_limits<double>::infinity());
    if (!std::isfinite(lo) || !std::isfinite(hi)) return all;
    return {static_cast<int>(std::lower_bound(centres.begin(), centres.end(), lo) - centres.begin()),
            static_cast<int>(std::upper_bound(centres.begin(), centres.end(), hi) - centres.begin())};
}

struct CellRect {
    CellRange rows, cols;
};

CellRect clearance_cells(const Shape& s, double req, const std::vector<double>& cx,
                         const std::vector<double>& cy, double res) {
    const CellRect all{{0, static_cast<int>(cy.size())}, {0, static_cast<int>(cx.size())}};
    if (!std::isfinite(req)) return all;
    double x0, y0, x1, y1;
    if (s.kind == "circle" || s.kind == "poly") {
        if (!std::isfinite(s.center.first) || !std::isfinite(s.center.second)) return all;
        double hx, hy;
        if (s.kind == "circle") {
            if (!std::isfinite(s.margin)) return all;
            hx = hy = std::max(s.margin, 0.0);
        } else {
            if (!std::isfinite(s.half.first) || !std::isfinite(s.half.second)) return all;
            hx = std::max(s.half.first, 0.0);
            hy = std::max(s.half.second, 0.0);
        }
        x0 = s.center.first - hx;
        x1 = s.center.first + hx;
        y0 = s.center.second - hy;
        y1 = s.center.second + hy;
    } else {
        if (!std::isfinite(s.p1.first) || !std::isfinite(s.p1.second) ||
            !std::isfinite(s.p2.first) || !std::isfinite(s.p2.second) ||
            !std::isfinite(s.margin))
            return all;
        const double radius = std::max(s.margin, 0.0);
        x0 = std::min(s.p1.first, s.p2.first) - radius;
        x1 = std::max(s.p1.first, s.p2.first) + radius;
        y0 = std::min(s.p1.second, s.p2.second) - radius;
        y1 = std::max(s.p1.second, s.p2.second) + radius;
    }
    const double clearance = std::max(req, 0.0);
    return {cell_range(cy, y0 - clearance, y1 + clearance, res),
            cell_range(cx, x0 - clearance, x1 + clearance, res)};
}

json net_class_of(const json& board, const json& net) {
    if (board.contains("nets") && board["nets"].is_array()) {
        for (const auto& n : board["nets"]) {
            if (n.is_object() && n.contains("name") && n["name"] == net)
                return n.contains("class") ? n["class"] : json(nullptr);
        }
    }
    return json(nullptr);
}

double net_class_clearance(const json& board, const json& net) {
    json cls = net_class_of(board, net);
    if (!cls.is_null() && cls.is_string() && board.contains("net_classes") &&
        board["net_classes"].is_object() && board["net_classes"].contains(cls.get<std::string>())) {
        const json& nc = board["net_classes"][cls.get<std::string>()];
        if (nc.is_object() && nc.contains("clearance")) return std::max(getf(nc["clearance"]), 0.0);
    }
    return 0.0;
}

// The board's copper besides its pours, each piece with the clearance of its net class.
// Collected once for all zones: both reading the shapes and looking up a net's class go
// through the whole board.
struct Obstacle {
    Shape shape;
    double class_clearance;
};

std::vector<Obstacle> copper_obstacles(const json& board) {
    std::map<json, double> by_net;
    std::vector<Obstacle> out;
    for (auto& s : copper_shapes(board)) {
        auto it = by_net.find(s.net);
        if (it == by_net.end())
            it = by_net.emplace(s.net, net_class_clearance(board, s.net)).first;
        out.push_back({std::move(s), it->second});
    }
    return out;
}

// Subtract the actual copper, not its outline. Even-odd scan lines keep voids
// available to lower-priority pours. Only real edges need a clearance band.
void carve_pour(std::vector<std::vector<bool>>& mask, const std::vector<double>& cx,
                const std::vector<double>& cy, double res, const json& ring, double clearance) {
    if (!ring.is_array() || ring.size() < 3) return;
    const auto poly = json_to_poly(ring);
    double x0, y0, x1, y1;
    poly_bbox(poly, x0, y0, x1, y1);
    const double req = clearance + res * 0.70711;
    if (x1 + req < cx.front() || x0 - req > cx.back() ||
        y1 + req < cy.front() || y0 - req > cy.back()) return;

    std::vector<std::vector<double>> crossings(cy.size());
    for (const auto& [a, b] : effective_polygon_edges(poly)) {
        Shape edge;
        edge.kind = "seg";
        edge.p1 = a;
        edge.p2 = b;
        const auto cells = clearance_cells(edge, req, cx, cy, res);
        for (int r = cells.rows.begin; r < cells.rows.end; ++r) {
            if ((a.second > cy[r]) != (b.second > cy[r]))
                crossings[r].push_back(a.first + (cy[r] - a.second) *
                                       (b.first - a.first) / (b.second - a.second));
            for (int c = cells.cols.begin; c < cells.cols.end; ++c)
                if (mask[r][c] && point_to_shape_dist(cx[c], cy[r], edge) < req)
                    mask[r][c] = false;
        }
    }
    for (size_t r = 0; r < cy.size(); ++r) {
        auto& xs = crossings[r];
        std::sort(xs.begin(), xs.end());
        for (size_t i = 1; i < xs.size(); i += 2) {
            const auto first = std::lower_bound(cx.begin(), cx.end(), xs[i - 1]);
            const auto last = std::upper_bound(first, cx.end(), xs[i]);
            std::fill(mask[r].begin() + (first - cx.begin()), mask[r].begin() + (last - cx.begin()), false);
        }
    }
}

// ---- thermal relief ----

struct ThermalPad {
    double cx, cy, r_copper, r_gap, spoke_half;
    Point a, b;  // centre line of an oval pad; both the centre for any other
    double reach() const { return r_gap + std::hypot(b.first - a.first, b.second - a.second) / 2.0; }
    bool voids(double px, double py) const {
        double dx = px - cx, dy = py - cy;
        Shape line;
        line.kind = "seg";
        line.p1 = a;
        line.p2 = b;
        double d = point_to_shape_dist(px, py, line);
        if (d >= r_gap || d <= r_copper) return false;
        bool in_spoke = (std::abs(dy) <= spoke_half) || (std::abs(dx) <= spoke_half);
        return !in_spoke;
    }
};

std::set<std::string> pad_layers_of(const json& pad, int n_cu) {
    return schema::pad_copper_layers(pad, n_cu);
}

std::vector<ThermalPad> thermal_pads(const json& board, const json& zone, const std::string& layer,
                                     const json& net) {
    json thermal = (zone.contains("thermal") && zone["thermal"].is_object()) ? zone["thermal"]
                                                                            : json::object();
    double gap = getf(thermal.contains("gap") ? thermal["gap"] : json(0.0));
    double spoke_w = getf(thermal.contains("spoke_width") ? thermal["spoke_width"] : json(0.0));
    int n_cu = n_cu_of(board);
    std::vector<ThermalPad> out;
    if (board.contains("footprints") && board["footprints"].is_array()) {
        for (const auto& fp : board["footprints"]) {
            if (!fp.contains("pads") || !fp["pads"].is_array()) continue;
            for (const auto& pad : fp["pads"]) {
                json pnet = pad.contains("net") ? pad["net"] : json(nullptr);
                if (!same_net(pnet, net)) continue;
                std::string ptype = pad.value("type", std::string("smd"));
                if (ptype != "tht" && ptype != "np_tht" && ptype != "connector") continue;
                if (!pad_layers_of(pad, n_cu).count(layer)) continue;
                auto [wx, wy] = schema::pad_world(fp, pad);
                double w = 0, h = 0;
                if (pad.contains("size") && pad["size"].is_array()) {
                    const json& size = pad["size"];
                    if (size.size() > 0) w = getf(size[0]);
                    h = (size.size() > 1) ? getf(size[1]) : w;
                }
                double r_copper = std::max(w, h) / 2.0;
                ThermalPad tp;
                tp.cx = wx;
                tp.cy = wy;
                tp.a = tp.b = {wx, wy};
                if (w != h && pad.value("shape", std::string()) == "oval") {
                    std::tie(tp.a, tp.b) = schema::oval_pad_axis(fp, pad);
                    r_copper = std::min(w, h) / 2.0;
                }
                tp.r_copper = r_copper;
                tp.r_gap = r_copper + std::max(gap, 0.0);
                tp.spoke_half = std::max(spoke_w, 0.0) / 2.0;
                out.push_back(tp);
            }
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const ThermalPad& a, const ThermalPad& b) {
        if (a.cx != b.cx) return a.cx < b.cx;
        return a.cy < b.cy;
    });
    return out;
}

// ---- outline polygons ----

std::vector<std::vector<Point>> outline_segments_chain(const json& board) {
    const auto segs = outline_segments(board);
    std::vector<std::vector<Point>> loops;
    if (segs.empty()) return loops;
    double tol = 1e-6;
    std::vector<std::pair<Point, Point>> remaining = segs;
    while (!remaining.empty()) {
        auto [a, b] = remaining.front();
        remaining.erase(remaining.begin());
        std::vector<Point> loop{a, b};
        bool changed = true;
        while (changed && !remaining.empty()) {
            changed = false;
            Point end = loop.back();
            for (size_t k = 0; k < remaining.size(); ++k) {
                const Point& c = remaining[k].first;
                const Point& d = remaining[k].second;
                if (std::abs(c.first - end.first) < tol && std::abs(c.second - end.second) < tol) {
                    loop.push_back(d);
                    remaining.erase(remaining.begin() + k);
                    changed = true;
                    break;
                }
                if (std::abs(d.first - end.first) < tol && std::abs(d.second - end.second) < tol) {
                    loop.push_back(c);
                    remaining.erase(remaining.begin() + k);
                    changed = true;
                    break;
                }
            }
        }
        if (loop.size() >= 3) {
            if (std::abs(loop.front().first - loop.back().first) < tol &&
                std::abs(loop.front().second - loop.back().second) < tol)
                loop.pop_back();
            loops.push_back(loop);
        }
    }
    return loops;
}

// ---- contour tracing ----

double signed_area(const std::vector<Point>& loop) {
    double s = 0.0;
    int n = (int)loop.size();
    for (int i = 0; i < n; ++i) {
        double x1 = loop[i].first, y1 = loop[i].second;
        double x2 = loop[(i + 1) % n].first, y2 = loop[(i + 1) % n].second;
        s += x1 * y2 - x2 * y1;
    }
    return s / 2.0;
}

std::vector<Point> simplify_collinear(const std::vector<Point>& loop) {
    if (loop.size() < 3) return loop;
    std::vector<Point> out;
    int n = (int)loop.size();
    for (int i = 0; i < n; ++i) {
        const Point& a = loop[(i - 1 + n) % n];
        const Point& b = loop[i];
        const Point& c = loop[(i + 1) % n];
        double cross = (b.first - a.first) * (c.second - b.second) -
                       (b.second - a.second) * (c.first - b.first);
        if (std::abs(cross) > 1e-12) out.push_back(b);
    }
    return out.empty() ? loop : out;
}

// boundary loops of a 4-connected component in grid-corner coords (mirrors _boundary_loops).
bool boundary_loops(const std::vector<std::vector<int>>& labels, int label,
                    const CellRect& box, std::vector<Point>& outer, std::vector<std::vector<Point>>& holes) {
    // Each corner has at most two outgoing edges, one per diagonal cell. They are followed last
    // in, first out, and loops start in the order their corners were found (as the Python did).
    struct Corner {
        unsigned char count = 0, out[2] = {0, 0};  // index into kStep
    };
    static const int kStep[4][2] = {{0, 1}, {1, 0}, {0, -1}, {-1, 0}};  // row, column
    const int width = box.cols.end - box.cols.begin + 1;
    std::vector<Corner> corners((size_t)width * (box.rows.end - box.rows.begin + 1));
    std::vector<size_t> found;
    auto add_edge = [&](int r, int c, int step) {
        const size_t at = (size_t)(r - box.rows.begin) * width + (c - box.cols.begin);
        if (corners[at].count == 0) found.push_back(at);
        corners[at].out[corners[at].count++] = (unsigned char)step;
    };
    auto in = [&](int r, int c) {
        return r >= box.rows.begin && r < box.rows.end && c >= box.cols.begin &&
               c < box.cols.end && labels[r][c] == label;
    };
    for (int r = box.rows.begin; r < box.rows.end; ++r)
        for (int c = box.cols.begin; c < box.cols.end; ++c) {
            if (labels[r][c] != label) continue;
            if (!in(r - 1, c)) add_edge(r, c, 0);
            if (!in(r, c + 1)) add_edge(r, c + 1, 1);
            if (!in(r + 1, c)) add_edge(r + 1, c + 1, 2);
            if (!in(r, c - 1)) add_edge(r + 1, c, 3);
        }
    std::vector<std::vector<Point>> loops;
    for (size_t next = 0; next < found.size();) {
        const size_t start = found[next];
        if (corners[start].count == 0) {
            ++next;
            continue;
        }
        int r = box.rows.begin + (int)(start / width), c = box.cols.begin + (int)(start % width);
        std::vector<Point> loop{{(double)c, (double)r}};
        size_t cur = start;
        while (corners[cur].count > 0) {
            const int* step = kStep[corners[cur].out[--corners[cur].count]];
            r += step[0];
            c += step[1];
            cur = (size_t)(r - box.rows.begin) * width + (c - box.cols.begin);
            loop.push_back({(double)c, (double)r});
            if (cur == start) break;
        }
        std::vector<Point> trimmed = (loop.back() == loop.front())
                                         ? std::vector<Point>(loop.begin(), loop.end() - 1)
                                         : loop;
        loops.push_back(simplify_collinear(trimmed));
    }
    if (loops.empty()) return false;
    // outer = max abs signed area (stable sort descending by abs area)
    std::vector<std::pair<double, std::vector<Point>>> areas;
    for (auto& lp : loops) areas.push_back({signed_area(lp), lp});
    std::stable_sort(areas.begin(), areas.end(),
                     [](const auto& a, const auto& b) { return std::abs(a.first) > std::abs(b.first); });
    outer = areas[0].second;
    if (signed_area(outer) < 0) std::reverse(outer.begin(), outer.end());
    holes.clear();
    for (size_t i = 1; i < areas.size(); ++i) {
        std::vector<Point> h = areas[i].second;
        if (!(areas[i].first < 0)) std::reverse(h.begin(), h.end());
        holes.push_back(h);
    }
    return true;
}

// A ring in runs of neighbouring corners, each with its box, so that the corner nearest to a
// hole is found without measuring every corner and a hole goes in without copying the ring.
class RunRing {
public:
    explicit RunRing(const std::vector<Point>& ring) { insert(0, ring); }

    // Joins `hole` to the ring by a seam between their closest corners (the first such pair
    // in ring order, then in hole order).
    void bridge(const std::vector<Point>& hole) {
        size_t br = 0, bi = 0, bj = 0;
        double x0, y0, x1, y1;
        poly_bbox(hole, x0, y0, x1, y1);
        // The corners are whole numbers, so these bounds are exact.
        auto apart = [&](double ax0, double ay0, double ax1, double ay1) {
            const double dx = std::max({0.0, x0 - ax1, ax0 - x1});
            const double dy = std::max({0.0, y0 - ay1, ay0 - y1});
            return dx * dx + dy * dy;
        };
        // The corner nearest to the hole's box gives a limit that few others are within.
        double nearest = std::numeric_limits<double>::infinity();
        Point start;
        for (const Run& run : runs_) {
            if (apart(run.x0, run.y0, run.x1, run.y1) >= nearest) continue;
            for (const Point& p : run.points)
                if (const double d = apart(p.first, p.second, p.first, p.second); d < nearest) {
                    nearest = d;
                    start = p;
                }
        }
        double best = std::numeric_limits<double>::infinity();
        for (const Point& h : hole)
            best = std::min(best, (start.first - h.first) * (start.first - h.first) +
                                      (start.second - h.second) * (start.second - h.second));
        best += 0.5;  // the pair found has to be at least as close
        for (size_t r = 0; r < runs_.size(); ++r) {
            const Run& run = runs_[r];
            if (apart(run.x0, run.y0, run.x1, run.y1) >= best) continue;
            for (size_t i = 0; i < run.points.size(); ++i) {
                const auto [x, y] = run.points[i];
                if (apart(x, y, x, y) >= best) continue;
                for (size_t j = 0; j < hole.size(); ++j) {
                    const double d = (x - hole[j].first) * (x - hole[j].first) +
                                     (y - hole[j].second) * (y - hole[j].second);
                    if (d < best) {
                        best = d;
                        br = r;
                        bi = i;
                        bj = j;
                    }
                }
            }
        }
        auto& points = runs_[br].points;
        std::vector<Point> seam(hole.begin() + bj, hole.end());
        seam.insert(seam.end(), hole.begin(), hole.begin() + bj + 1);
        seam.insert(seam.end(), points.begin() + bi, points.end());
        points.resize(bi + 1);  // its box may now be larger than needed, which is safe
        insert(br + 1, seam);
    }

    std::vector<Point> points() const {
        std::vector<Point> out;
        for (const Run& run : runs_) out.insert(out.end(), run.points.begin(), run.points.end());
        return out;
    }

private:
    struct Run {
        std::vector<Point> points;
        double x0, y0, x1, y1;
    };
    void insert(size_t at, const std::vector<Point>& points) {
        constexpr size_t kRun = 64;
        std::vector<Run> added;
        for (size_t i = 0; i < points.size(); i += kRun) {
            Run run;
            run.points.assign(points.begin() + i, points.begin() + std::min(i + kRun, points.size()));
            poly_bbox(run.points, run.x0, run.y0, run.x1, run.y1);
            added.push_back(std::move(run));
        }
        runs_.insert(runs_.begin() + at, std::make_move_iterator(added.begin()),
                     std::make_move_iterator(added.end()));
    }
    std::vector<Run> runs_;
};

std::vector<Point> trace_component(const std::vector<std::vector<int>>& labels, int label,
                                   const CellRect& box, double x0, double y0, double res) {
    std::vector<Point> outer;
    std::vector<std::vector<Point>> holes;
    if (!boundary_loops(labels, label, box, outer, holes)) return {};
    RunRing ring(outer);
    for (const auto& hole : holes) ring.bridge(hole);
    std::vector<Point> world;
    for (const auto& p : ring.points()) world.push_back({x0 + p.first * res, y0 + p.second * res});
    return world;
}

// mask -> polygons (mirrors _mask_to_polygons): 4-conn labelling, drop < min_cells, trace.
json mask_to_polygons(const std::vector<std::vector<bool>>& mask, int ny, int nx, double x0,
                      double y0, double res, int min_cells) {
    json polys = json::array();
    std::vector<std::vector<int>> labels(ny, std::vector<int>(nx, 0));
    std::vector<std::pair<int, CellRect>> islands;  // label and the cells it spans
    int cur = 0;
    for (int sr = 0; sr < ny; ++sr) {
        for (int sc = 0; sc < nx; ++sc) {
            if (!mask[sr][sc] || labels[sr][sc]) continue;
            ++cur;
            std::vector<std::pair<int, int>> stack{{sr, sc}};
            labels[sr][sc] = cur;
            int count = 0;
            CellRect box{{sr, sr + 1}, {sc, sc + 1}};
            const int dr[4] = {1, -1, 0, 0};
            const int dc[4] = {0, 0, 1, -1};
            while (!stack.empty()) {
                auto [r, c] = stack.back();
                stack.pop_back();
                ++count;
                box.rows = {std::min(box.rows.begin, r), std::max(box.rows.end, r + 1)};
                box.cols = {std::min(box.cols.begin, c), std::max(box.cols.end, c + 1)};
                for (int k = 0; k < 4; ++k) {
                    int nr = r + dr[k], nc = c + dc[k];
                    if (nr >= 0 && nr < ny && nc >= 0 && nc < nx && mask[nr][nc] && !labels[nr][nc]) {
                        labels[nr][nc] = cur;
                        stack.push_back({nr, nc});
                    }
                }
            }
            if (count >= min_cells) islands.push_back({cur, box});
        }
    }
    for (const auto& [label, box] : islands) {
        std::vector<Point> ring = trace_component(labels, label, box, x0, y0, res);
        if (ring.size() >= 3) {
            json jp = json::array();
            for (const auto& p : ring) jp.push_back(json::array({p.first, p.second}));
            polys.push_back(jp);
        }
    }
    return polys;
}

json fill_zone(const json& board, const json& zone, double resolution,
               const std::vector<Obstacle>& copper) {
    if (!zone.contains("polygon") || !zone["polygon"].is_array() || zone["polygon"].size() < 3)
        return json::array();
    std::vector<Point> poly = json_to_poly(zone["polygon"]);
    std::string layer = zone.value("layer", std::string());
    json net = zone.contains("net") ? zone["net"] : json(nullptr);

    double rules_clear = 0.0;
    if (board.contains("rules") && board["rules"].is_object())
        rules_clear = getf(board["rules"].contains("clearance") ? board["rules"]["clearance"] : json(0.0));
    double base_clear = std::max(
        std::max(getf(zone.contains("clearance") ? zone["clearance"] : json(0.0)), rules_clear),
        net_class_clearance(board, net));

    double minx, miny, maxx, maxy;
    poly_bbox(poly, minx, miny, maxx, maxy);
    auto outline_polys = outline_segments_chain(board);
    if (!outline_polys.empty()) {
        double oxmin = std::numeric_limits<double>::infinity();
        double oymin = std::numeric_limits<double>::infinity();
        double oxmax = -std::numeric_limits<double>::infinity();
        double oymax = -std::numeric_limits<double>::infinity();
        for (const auto& op : outline_polys)
            for (const auto& p : op) {
                oxmin = std::min(oxmin, p.first);
                oymin = std::min(oymin, p.second);
                oxmax = std::max(oxmax, p.first);
                oymax = std::max(oymax, p.second);
            }
        minx = std::max(minx, oxmin);
        miny = std::max(miny, oymin);
        maxx = std::min(maxx, oxmax);
        maxy = std::min(maxy, oymax);
    }
    if (maxx <= minx || maxy <= miny) return json::array();

    double res = resolution;
    int nx = std::max(1, (int)std::ceil((maxx - minx) / res));
    int ny = std::max(1, (int)std::ceil((maxy - miny) / res));
    const long MAX_CELLS = 4000000;
    if ((long)nx * ny > MAX_CELLS) {
        double scale = std::sqrt((double)nx * ny / MAX_CELLS);
        res *= scale;
        nx = std::max(1, (int)std::ceil((maxx - minx) / res));
        ny = std::max(1, (int)std::ceil((maxy - miny) / res));
    }

    std::vector<double> cx(nx), cy(ny);
    for (int i = 0; i < nx; ++i) cx[i] = minx + (i + 0.5) * res;
    for (int i = 0; i < ny; ++i) cy[i] = miny + (i + 0.5) * res;

    // 1) inside the zone polygon and 2) inside the board outline (even-odd union of fills)
    std::vector<std::vector<bool>> mask(ny, std::vector<bool>(nx, false));
    for (int r = 0; r < ny; ++r) {
        fill_row(mask[r], cx, cy[r], {poly});
        if (outline_polys.empty()) continue;
        std::vector<bool> inside(nx, false);
        fill_row(inside, cx, cy[r], outline_polys);
        for (int c = 0; c < nx; ++c) mask[r][c] = mask[r][c] && inside[c];
    }

    // 3) subtract clearance around DIFFERENT-net copper on this layer
    for (const auto& [s, class_clearance] : copper) {
        if (!s.layers.count(layer) || same_net(s.net, net)) continue;
        // The mask is tested at cell centres but the copper is the whole cell, whose corner
        // is half a diagonal nearer; without that the pour breaks the rule it is poured to.
        double req = std::max(base_clear, class_clearance);
        if (req > 0) req += res * 0.70711;
        const CellRect cells = clearance_cells(s, req, cx, cy, res);
        for (int r = cells.rows.begin; r < cells.rows.end; ++r)
            for (int c = cells.cols.begin; c < cells.cols.end; ++c)
                if (mask[r][c] && point_to_shape_dist(cx[c], cy[r], s) < req) mask[r][c] = false;
    }

    // KiCad rule areas that do not allow copper pours on this layer
    for (const Keepout& area : keepout_areas(board)) {
        if (!area.pour || !area.layers.count(layer)) continue;
        json ring = json::array();
        for (const auto& [x, y] : area.polygon) ring.push_back(json::array({x, y}));
        carve_pour(mask, cx, cy, res, ring, 0.0);
    }

    if (board.contains("zones") && board["zones"].is_array()) {
        for (const auto& other : board["zones"]) {
            if (!other.contains("filled_polys") || other.value("layer", "") != layer ||
                same_net(other.value("net", json(nullptr)), net)) continue;
            const double req = std::max({base_clear, getf(other.value("clearance", json(0))),
                                         net_class_clearance(board, other.value("net", json(nullptr)))});
            for (const auto& ring : other["filled_polys"]) carve_pour(mask, cx, cy, res, ring, req);
        }
    }

    // ...and the gap a fab needs to the edge of the board
    double edge_clear = 0.0;
    if (board.contains("rules") && board["rules"].is_object() &&
        board["rules"].contains("edge_clearance"))
        edge_clear = getf(board["rules"]["edge_clearance"]);
    if (edge_clear > 0) {
        for (const auto& loop : outline_polys)
            for (size_t i = 0; i < loop.size(); ++i) {
                Shape edge;
                edge.kind = "seg";
                edge.p1 = loop[i];
                edge.p2 = loop[(i + 1) % loop.size()];
                const double req = edge_clear + res * 0.70711;
                const CellRect cells = clearance_cells(edge, req, cx, cy, res);
                for (int r = cells.rows.begin; r < cells.rows.end; ++r)
                    for (int c = cells.cols.begin; c < cells.cols.end; ++c)
                        if (mask[r][c] && point_to_shape_dist(cx[c], cy[r], edge) < req)
                            mask[r][c] = false;
            }
    }

    // 4) thermal relief
    auto tpads = thermal_pads(board, zone, layer, net);
    for (const auto& tp : tpads) {
        CellRect cells{{0, ny}, {0, nx}};
        // A nonfinite coordinate can make hypot NaN, for which voids() need
        // not reject points outside r_gap. Preserve that predicate's behavior.
        if (std::isfinite(tp.cx) && std::isfinite(tp.cy) && std::isfinite(tp.r_copper) &&
            std::isfinite(tp.r_gap) && std::isfinite(tp.spoke_half)) {
            cells = {cell_range(cy, tp.cy - tp.reach(), tp.cy + tp.reach(), res),
                     cell_range(cx, tp.cx - tp.reach(), tp.cx + tp.reach(), res)};
        }
        for (int r = cells.rows.begin; r < cells.rows.end; ++r)
            for (int c = cells.cols.begin; c < cells.cols.end; ++c)
                if (mask[r][c] && tp.voids(cx[c], cy[r])) mask[r][c] = false;
    }

    // 5) trace to polygons, dropping islands below min_width^2
    double min_width = getf(zone.contains("min_width") ? zone["min_width"] : json(0.0));
    double min_island_area = std::max(min_width * min_width, 0.0);
    int min_cells =
        min_island_area > 0 ? std::max(1, (int)std::floor(min_island_area / (res * res))) : 1;

    return mask_to_polygons(mask, ny, nx, minx, miny, res, min_cells);
}

}  // namespace

json fill_zone(const json& board, const json& zone, double resolution) {
    return fill_zone(board, zone, resolution, copper_obstacles(board));
}

json fill_zones(const json& board, double resolution, bool keep_filled) {
    json out = board;  // deep copy
    if (!schema::is_board(out)) return out;
    std::set<std::string> cu;
    for (const auto& l : schema::copper_layer_ids(n_cu_of(out))) cu.insert(l);
    if (out.contains("zones") && out["zones"].is_array()) {
        // Clear every stale fill first. Sort references so board order stays
        // stable for edits, serialization, and ties between equal priorities.
        std::vector<json*> order;
        for (auto& zone : out["zones"]) {
            if (keep_filled && (zone.contains("kicad_extra") ||
                                !zone.value("filled_polys", json::array()).empty()))
                continue;
            zone["filled_polys"] = json::array();
            if (cu.count(zone.value("layer", ""))) order.push_back(&zone);
        }
        std::stable_sort(order.begin(), order.end(), [](const json* a, const json* b) {
            return a->value("priority", 0.0) > b->value("priority", 0.0);
        });
        // A pour only makes room for the pours on its own layer that were filled before it.
        std::map<std::string, std::vector<json*>> by_layer;
        for (auto* zone : order) by_layer[zone->value("layer", "")].push_back(zone);
        const auto copper = order.empty() ? std::vector<Obstacle>{} : copper_obstacles(out);
        std::vector<const std::vector<json*>*> layers;
        for (const auto& [name, zones] : by_layer) layers.push_back(&zones);
        pool::shared().parallel_for(static_cast<int>(layers.size()), [&](int i) {
            for (auto* zone : *layers[i])
                (*zone)["filled_polys"] = fill_zone(out, *zone, resolution, copper);
        });
    }
    return out;
}

std::vector<std::string> settle_zone_priority(json& board, const std::string& zone_id) {
    struct Item {
        json* zone;
        double before, priority, area, x0, y0, x1, y1;
    };
    std::vector<Item> items;
    std::vector<std::string> raised;
    for (auto& zone : board["zones"]) {
        const json net = zone.value("net", json());
        if (!net.is_string() || net == "") continue;
        const auto poly = json_to_poly(zone.value("polygon", json::array()));
        Item item{&zone, zone.value("priority", 0.0), zone.value("priority", 0.0),
                  std::abs(signed_area(poly)), 0, 0, 0, 0};
        poly_bbox(poly, item.x0, item.y0, item.x1, item.y1);
        items.push_back(item);
    }
    std::stable_sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        return a.before != b.before ? a.before < b.before : a.area > b.area;
    });
    for (size_t i = 0; i < items.size(); ++i) {
        Item& over = items[i];
        for (size_t k = 0; k < i; ++k) {
            const Item& under = items[k];
            if (over.before == under.before && over.zone->value("id", "") != zone_id &&
                under.zone->value("id", "") != zone_id)
                continue;
            if (over.zone->value("layer", "") == under.zone->value("layer", "") &&
                !same_net(over.zone->value("net", json(nullptr)),
                          under.zone->value("net", json(nullptr))) &&
                over.x0 <= under.x1 && under.x0 <= over.x1 && over.y0 <= under.y1 &&
                under.y0 <= over.y1)
                over.priority = std::max(over.priority, under.priority + 1);
        }
        if (over.priority != over.before && over.priority <= 2147483647) {
            (*over.zone)["priority"] = static_cast<int>(over.priority);
            raised.push_back(over.zone->value("id", ""));
        }
    }
    return raised;
}

}  // namespace chudware::ecad
