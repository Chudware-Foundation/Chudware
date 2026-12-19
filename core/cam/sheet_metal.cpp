// core/cam/sheet_metal.cpp — see sheet_metal.h. The press-brake planner works on 2D
// cross-sections: for the bend being formed, the bends parallel to it lie along one
// line across the part, so the part is a chain of straight legs joined at those bends.
// The chain is placed in the die at the start and the end of the stroke and checked
// against the punch, punch holder, die and lower beam outlines with Clipper2. Formed
// bends that cross the current one are checked on the plan view (a flange standing over
// the bend line blocks the punch; one hanging toward the die blocks the part).
#include "cam/sheet_metal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <set>
#include <stdexcept>

#include "cam/geometry.h"

namespace chudware {
namespace cam {
namespace sheet {

namespace {

constexpr double kPi = 3.14159265358979323846;
double rad(double deg) { return deg * kPi / 180.0; }

Vec2 add(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }
Vec2 sub(Vec2 a, Vec2 b) { return {a.x - b.x, a.y - b.y}; }
Vec2 mul(Vec2 a, double k) { return {a.x * k, a.y * k}; }
double dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }

double number(const json& j, const char* key, double dflt) {
    if (!j.is_object() || !j.contains(key) || j[key].is_null()) return dflt;
    if (!j[key].is_number()) throw std::invalid_argument(std::string(key) + " must be a number");
    const double v = j[key].get<double>();
    if (!std::isfinite(v)) throw std::invalid_argument(std::string(key) + " must be finite");
    return v;
}

double round_to(double v, double step) { return std::round(v / step) * step; }

// A length or angle for a message: two decimals, trailing zeros dropped.
std::string mm(double v) {
    char buf[48];
    std::snprintf(buf, sizeof buf, "%.2f", v);
    std::string s(buf);
    while (s.back() == '0') s.pop_back();
    if (s.back() == '.') s.pop_back();
    return s;
}

}  // namespace

// ───────────────────────────────────────────────────────────── bend math ──
double outside_setback(double angle_deg, double inner_radius, double thickness) {
    return (inner_radius + thickness) * std::tan(rad(angle_deg) / 2.0);
}

double bend_deduction(double angle_deg, double inner_radius, double thickness, double allowance) {
    return 2.0 * outside_setback(angle_deg, inner_radius, thickness) - allowance;
}

double k_factor(double angle_deg, double inner_radius, double thickness, double allowance) {
    if (angle_deg <= 0 || thickness <= 0) return 0.0;
    return (allowance / rad(angle_deg) - inner_radius) / thickness;
}

// ─────────────────────────────────────────────────────────── flat blank I/O ──
FlatBlank FlatBlank::from_json(const json& j) {
    if (!j.is_object()) throw std::invalid_argument("flat must be an object");
    FlatBlank b;
    b.thickness = number(j, "thickness", 0.0);
    if (!(b.thickness > 0)) throw std::invalid_argument("flat.thickness must be > 0");
    b.material = j.value("material", std::string());
    b.cam_material = j.value("cam_material", std::string());
    b.uts_mpa = number(j, "uts_mpa", 0.0);
    if (b.uts_mpa < 0) throw std::invalid_argument("flat.uts_mpa must be >= 0");
    b.outer = path2_from_json(j.value("outer", json::array()));
    if (b.outer.size() < 3 || geo::area(b.outer) <= 1e-9)
        throw std::invalid_argument("flat.outer must be a closed contour of 3+ points");
    b.outer = geo::ensure_ccw(b.outer);
    for (const auto& h : j.value("holes", json::array())) {
        Path2 p = path2_from_json(h);
        if (p.size() < 3) throw std::invalid_argument("flat.holes entries need 3+ points");
        b.holes.push_back(geo::ensure_cw(p));
    }
    const json bends = j.value("bends", json::array());
    if (!bends.is_array()) throw std::invalid_argument("flat.bends must be an array");
    for (std::size_t i = 0; i < bends.size(); ++i) {
        const json& e = bends[i];
        const std::string at = "flat.bends[" + std::to_string(i) + "]";
        if (!e.is_object()) throw std::invalid_argument(at + " must be an object");
        FlatBend fb;
        fb.id = e.value("id", "B" + std::to_string(i + 1));
        fb.feature_id = e.value("feature_id", std::string());
        const json line = e.value("line", json::array());
        if (!line.is_array() || line.size() != 2)
            throw std::invalid_argument(at + ".line must be [[x,y],[x,y]]");
        fb.p0 = vec2_from_json(line[0]);
        fb.p1 = vec2_from_json(line[1]);
        if (std::hypot(fb.p1.x - fb.p0.x, fb.p1.y - fb.p0.y) <= 1e-6)
            throw std::invalid_argument(at + ".line has zero length");
        if (e.contains("direction")) {
            const std::string d = e["direction"].is_string() ? e["direction"].get<std::string>() : "";
            if (d != "up" && d != "down") throw std::invalid_argument(at + ".direction must be up|down");
            fb.up = d == "up";
        } else {
            fb.up = e.value("up", true);
        }
        fb.angle = number(e, "angle_deg", 90.0);
        if (!(fb.angle > 0 && fb.angle <= 180))
            throw std::invalid_argument(at + ".angle_deg must be in (0, 180]");
        fb.inner_radius = number(e, "inner_radius", b.thickness);
        if (fb.inner_radius < 0) throw std::invalid_argument(at + ".inner_radius must be >= 0");
        if (e.contains("bend_allowance") && !e["bend_allowance"].is_null()) {
            fb.allowance = number(e, "bend_allowance", 0.0);
        } else {
            const double k = number(e, "k_factor", 0.45);
            if (k < 0 || k > 1) throw std::invalid_argument(at + ".k_factor must be in 0..1");
            fb.allowance = rad(fb.angle) * (fb.inner_radius + k * b.thickness);
        }
        if (!(fb.allowance > 0)) throw std::invalid_argument(at + ".bend_allowance must be > 0");
        b.bends.push_back(fb);
    }
    return b;
}

json FlatBlank::to_json() const {
    Vec2 lo, hi;
    geo::bbox(outer, lo, hi);
    json contours = json::array({cam::to_json(outer)});
    json hj = json::array();
    for (const auto& h : holes) {
        hj.push_back(cam::to_json(h));
        contours.push_back(cam::to_json(h));
    }
    json bj = json::array();
    for (const auto& b : bends) {
        bj.push_back({{"id", b.id},
                      {"feature_id", b.feature_id},
                      {"line", json::array({cam::to_json(b.p0), cam::to_json(b.p1)})},
                      {"length", std::hypot(b.p1.x - b.p0.x, b.p1.y - b.p0.y)},
                      {"direction", b.up ? "up" : "down"},
                      {"angle_deg", b.angle},
                      {"inner_radius", b.inner_radius},
                      {"bend_allowance", b.allowance},
                      {"bend_deduction", bend_deduction(b.angle, b.inner_radius, thickness, b.allowance)},
                      {"outside_setback", outside_setback(b.angle, b.inner_radius, thickness)},
                      {"k_factor", k_factor(b.angle, b.inner_radius, thickness, b.allowance)}});
    }
    return {{"schema", "aicad.sheet_flat/1"},
            {"thickness", thickness},
            {"material", material},
            {"cam_material", cam_material},
            {"uts_mpa", uts_mpa > 0 ? json(uts_mpa) : json(nullptr)},
            {"outer", cam::to_json(outer)},
            {"holes", hj},
            {"contours", contours},
            {"bbox", {{"min", {lo.x, lo.y, 0.0}}, {"max", {hi.x, hi.y, thickness}}}},
            {"bends", bj}};
}

// ─────────────────────────────────────────────────────────── cutting setup ──
const char* default_post(MachineKind process) {
    switch (process) {
        case MachineKind::Laser: return "grbl_laser";
        case MachineKind::Plasma: return "mach3_plasma";
        case MachineKind::Waterjet: return "waterjet";
        default: throw std::invalid_argument("process must be laser, plasma or waterjet");
    }
}

CutSetup cut_setup(const FlatBlank& blank, const CutOptions& o) {
    CutSetup out;
    Setup& su = out.setup;
    Machine& m = su.machine;
    m.kind = o.process;
    Tool& head = out.head;
    head.number = o.tool_number;
    // Process defaults: a 3 x 1.5 m table and typical published kerfs / standoffs.
    double kerf = 0, pierce_h = 0, cut_h = 0, pierce_s = 0;
    switch (o.process) {
        case MachineKind::Laser:
            m.name = "Laser cutter"; m.travel = {3000, 1500, 100};
            head.type = ToolType::LaserHead; head.name = "Laser head"; head.diameter = 0.2;
            kerf = 0.2; pierce_h = 1.5; cut_h = 1.0; pierce_s = 0.2;
            break;
        case MachineKind::Plasma:
            m.name = "Plasma table"; m.travel = {3000, 1500, 100};
            head.type = ToolType::PlasmaTorch; head.name = "Plasma torch"; head.diameter = 1.5;
            kerf = 1.5; pierce_h = 3.8; cut_h = 1.5; pierce_s = 0.5;
            break;
        case MachineKind::Waterjet:
            m.name = "Waterjet"; m.travel = {3000, 1500, 150};
            head.type = ToolType::WaterjetHead; head.name = "Waterjet head"; head.diameter = 0.9;
            kerf = 0.9; pierce_h = 3.0; cut_h = 3.0; pierce_s = 1.0;
            break;
        default:
            throw std::invalid_argument("process must be laser, plasma or waterjet");
    }
    if (o.kerf >= 0) kerf = o.kerf;
    m.kerf = kerf;
    m.has_coolant = m.has_flood = m.has_mist = false;
    m.max_rpm = 0;

    const double t = blank.thickness;
    Vec2 lo, hi;
    geo::bbox(blank.outer, lo, hi);
    su.name = "Sheet blank";
    su.stock.type = StockType::Box;
    su.stock.min = {lo.x - o.margin, lo.y - o.margin, 0.0};
    su.stock.max = {hi.x + o.margin, hi.y + o.margin, t};
    su.stock.material = blank.cam_material.empty() ? "steel_mild" : blank.cam_material;

    auto cut_op = [&](const std::string& name, CompSide side, const std::vector<Path2>& paths) {
        Operation op;
        op.name = name;
        op.type = OpType::Cut2D;
        op.tool_number = head.number;
        op.comp_side = side;
        op.heights.top = t;
        op.heights.bottom = 0.0;
        op.heights.retract = t + 5.0;
        op.heights.clearance = t + 15.0;
        op.pierce_height = pierce_h;
        op.cut_height = cut_h;
        op.pierce_delay = pierce_s;
        op.coolant = "off";
        // A laser cuts at full power. Posts write it as the S word on the beam-on line; GRBL
        // starts at S0, so without one the beam fires at zero power and cuts nothing.
        if (o.process == MachineKind::Laser) op.power = 1.0;
        json contours = json::array();
        for (const auto& p : paths) contours.push_back(cam::to_json(p));
        op.geometry["contours"] = contours;
        return op;
    };
    // Inner features first: the part stays held by the skeleton until its outline is cut.
    if (!blank.holes.empty())
        su.operations.push_back(cut_op("Cut holes", CompSide::Right, blank.holes));
    su.operations.push_back(cut_op("Cut outline", CompSide::Left, {blank.outer}));
    if (o.etch_bends && !blank.bends.empty()) {
        std::vector<Path2> lines;
        for (const auto& b : blank.bends) lines.push_back({b.p0, b.p1});
        Operation etch = cut_op("Etch bend lines", CompSide::On, lines);
        etch.lead_in.type = LeadType::None;
        etch.lead_out.type = LeadType::None;
        etch.power = 0.1;            // marking power; the head must not pierce
        etch.pierce_delay = 0.0;
        etch.extra["purpose"] = "bend_mark";
        su.operations.push_back(etch);
    }
    return out;
}

// ───────────────────────────────────────────────────────── bend planning ──
namespace {

struct Line {
    Vec2 o, d, n;   // origin, unit direction, unit normal (d rotated +90 deg)
    double length = 0;
};

Line line_of(const FlatBend& b) {
    Line l;
    l.o = b.p0;
    const Vec2 v = sub(b.p1, b.p0);
    l.length = std::hypot(v.x, v.y);
    l.d = mul(v, 1.0 / l.length);
    l.n = {-l.d.y, l.d.x};
    return l;
}

// s-range (signed distance along the normal) of the blank inside the strip the bend
// line sweeps across the part, u in [0, length].
bool strip_extent(const Path2& outer, const Line& l, double& lo, double& hi) {
    lo = std::numeric_limits<double>::infinity();
    hi = -lo;
    const std::size_t n = outer.size();
    for (std::size_t i = 0; i < n; ++i) {
        const Vec2 a = outer[i], b = outer[(i + 1) % n];
        const double ua = dot(sub(a, l.o), l.d), ub = dot(sub(b, l.o), l.d);
        const double sa = dot(sub(a, l.o), l.n), sb = dot(sub(b, l.o), l.n);
        double t0 = 0, t1 = 1;
        if (std::fabs(ub - ua) < 1e-12) {
            if (ua < -1e-9 || ua > l.length + 1e-9) continue;
        } else {
            double ta = (0 - ua) / (ub - ua), tb = (l.length - ua) / (ub - ua);
            if (ta > tb) std::swap(ta, tb);
            t0 = std::max(0.0, ta);
            t1 = std::min(1.0, tb);
            if (t0 > t1) continue;
        }
        for (double t : {t0, t1}) {
            const double s = sa + (sb - sa) * t;
            lo = std::min(lo, s);
            hi = std::max(hi, s);
        }
    }
    return lo < -1e-6 && hi > 1e-6;
}

struct Tooling {
    double punch_height = 100, punch_angle = 86, punch_width = 26;
    Path2 punch_profile;  // custom, tip at (0, 0), +Z up; empty = standard straight punch
    double v = 0, die_angle = 88, die_width = 0, die_height = 60;
    Path2 die_profile;    // custom, V centre at (0, 0) on the shoulder line; empty = standard
    double min_flange_factor = 0.7;
    double max_force_kn = 0, max_length = 0, gauge_min = 0, gauge_max = 1000;
};

// Punch half width at height h above its tip (standard straight punch).
double punch_half_width(const Tooling& t, double h) {
    return std::min(t.punch_width / 2.0, std::max(0.0, h) * std::tan(rad(t.punch_angle) / 2.0));
}

struct Obstacle {
    std::string name;
    Region region;
};

Region rect(double x0, double y0, double x1, double y1) {
    Region r;
    r.outer = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    return r;
}

Region translated(const Path2& p, double dx, double dy) {
    Region r;
    for (const auto& v : p) r.outer.push_back({v.x + dx, v.y + dy});
    r.outer = geo::ensure_ccw(r.outer);
    return r;
}

// Tool outlines in the brake frame: die shoulders on z = 0, V centred on x = 0; the
// punch tip at (0, tip_z).
std::vector<Obstacle> obstacles(const Tooling& t, double tip_z) {
    std::vector<Obstacle> obs;
    if (!t.punch_profile.empty()) {
        obs.push_back({"punch", translated(t.punch_profile, 0, tip_z)});
    } else {
        const double hw = t.punch_width / 2.0;
        const double h1 = hw / std::tan(rad(t.punch_angle) / 2.0);
        Region p;
        p.outer = {{0, tip_z}, {hw, tip_z + h1}, {hw, tip_z + t.punch_height},
                   {-hw, tip_z + t.punch_height}, {-hw, tip_z + h1}};
        p.outer = geo::ensure_ccw(p.outer);
        obs.push_back({"punch", p});
    }
    obs.push_back({"punch holder", rect(-60, tip_z + t.punch_height, 60, tip_z + t.punch_height + 300)});
    if (!t.die_profile.empty()) {
        obs.push_back({"die", translated(t.die_profile, 0, 0)});
    } else {
        const double depth = (t.v / 2.0) / std::tan(rad(t.die_angle) / 2.0);
        Region d;
        d.outer = {{-t.die_width / 2, 0}, {-t.v / 2, 0}, {0, -depth}, {t.v / 2, 0},
                   {t.die_width / 2, 0}, {t.die_width / 2, -t.die_height},
                   {-t.die_width / 2, -t.die_height}};
        d.outer = geo::ensure_ccw(d.outer);
        obs.push_back({"die", d});
    }
    obs.push_back({"lower beam", rect(-100, -t.die_height - 300, 100, -t.die_height)});
    return obs;
}

// The sheet as a ribbon of its thickness around a midline polyline.
std::vector<Region> ribbon(const Path2& midline, double thickness) {
    std::vector<Region> out;
    if (midline.size() < 2) return out;
    for (auto& p : geo::offset_open({midline}, thickness / 2.0, geo::JoinType::Miter, false)) {
        Region r;
        r.outer = geo::ensure_ccw(p);
        out.push_back(r);
    }
    return out;
}

double overlap_area(const std::vector<Region>& a, const Region& b) {
    double area = 0;
    for (const auto& r : geo::boolean_op(geo::ClipOp::Intersection, a, {b})) area += geo::region_area(r);
    return area;
}

struct Planner {
    const FlatBlank& blank;
    Tooling tool;
    double uts = 0;
    double T = 0;

    struct Info {
        Line line;
        double lo = 0, hi = 0;  // blank extent along the normal on each side
        double ossb = 0;
        // parallel bends on the -n side [0] and the +n side [1]: (index, |s|), nearest first
        std::vector<std::pair<int, double>> side[2];
        double outside_min = 0;  // shorter outside flange to the blank edge
    };
    std::vector<Info> info;

    explicit Planner(const FlatBlank& b) : blank(b), T(b.thickness) {}

    double leg_outside(int c, double flat, int j) const {
        const FlatBend& bc = blank.bends[c];
        double out = flat - bc.allowance / 2.0 + info[c].ossb;
        if (j >= 0) out += info[j].ossb - blank.bends[j].allowance / 2.0;
        return out;
    }

    double min_flange() const { return tool.min_flange_factor * tool.v; }

    // Midline of one side of bend c, in the part frame (x outward along sigma * n, y = +Z
    // of the flat frame); `first_formed` is the point index of the first formed bend.
    Path2 chain(int c, int sigma, const std::vector<bool>& formed, int& first_formed,
                int& nearest_formed, double& leg) const {
        const int k = sigma > 0 ? 1 : 0;
        const double extent = sigma > 0 ? info[c].hi : -info[c].lo;
        Path2 pts{{0, 0}};
        double phi = sigma > 0 ? 0 : kPi;
        double prev = 0;
        first_formed = -1;
        nearest_formed = -1;
        leg = extent;
        Vec2 pos{0, 0};
        for (const auto& [j, s] : info[c].side[k]) {
            if (s >= extent) break;
            pos = add(pos, mul(Vec2{std::cos(phi), std::sin(phi)}, s - prev));
            prev = s;
            pts.push_back(pos);
            if (!formed[j]) continue;
            if (first_formed < 0) {
                first_formed = static_cast<int>(pts.size()) - 1;
                nearest_formed = j;
                leg = s;
            }
            const double turn = rad(blank.bends[j].angle) * (blank.bends[j].up ? 1 : -1) * sigma;
            phi += turn;
        }
        pos = add(pos, mul(Vec2{std::cos(phi), std::sin(phi)}, extent - prev));
        pts.push_back(pos);
        return pts;
    }

    // Part frame -> brake frame: the punch side up, the side rotated by the half angle,
    // the legs resting on the die shoulders.
    Path2 place(const Path2& pts, int c, int sigma, double half) const {
        const bool up = blank.bends[c].up;
        const double a = sigma * half;
        const double z_low = -(tool.v / 2.0) * std::tan(half);
        const double z_mid = z_low + (T / 2.0) / std::cos(half);
        Path2 out;
        for (const auto& p : pts) {
            const double y = up ? p.y : -p.y;
            out.push_back({p.x * std::cos(a) - y * std::sin(a), p.x * std::sin(a) + y * std::cos(a) + z_mid});
        }
        return out;
    }

    double tip_z(double half) const {
        return -(tool.v / 2.0) * std::tan(half) + T / std::cos(half);
    }

    struct Eval {
        bool ok = true;
        std::string code, reason;
        json step;
    };

    Eval evaluate(int c, const std::vector<bool>& formed) const {
        Eval ev;
        const FlatBend& b = blank.bends[c];
        const Info& in = info[c];
        auto fail = [&](const std::string& code, const std::string& reason) {
            ev.ok = false;
            ev.code = code;
            ev.reason = reason;
            return ev;
        };
        const double half = rad(b.angle) / 2.0;
        json warnings = json::array();

        Path2 side_pts[2];
        int first[2], nearest[2];
        double leg[2];
        for (int k = 0; k < 2; ++k)
            side_pts[k] = chain(c, k ? 1 : -1, formed, first[k], nearest[k], leg[k]);
        for (int k = 0; k < 2; ++k) {
            if (nearest[k] < 0) continue;
            const double out = leg_outside(c, leg[k], nearest[k]);
            if (out + 1e-9 < min_flange())
                return fail("short_leg",
                            b.id + ": only " + mm(out) +
                                " mm to the formed bend " + blank.bends[nearest[k]].id +
                                ", less than the die's minimum flange " +
                                mm(min_flange()) + " mm");
        }

        // Cross-section clearance at the start and at the bottom of the stroke.
        for (double h : {0.0, half}) {
            const auto obs = obstacles(tool, tip_z(h));
            for (int k = 0; k < 2; ++k) {
                if (first[k] < 0) continue;
                Path2 tail(side_pts[k].begin() + first[k], side_pts[k].end());
                const auto part = ribbon(place(tail, c, k ? 1 : -1, h), T - 0.02);
                for (const auto& ob : obs)
                    if (overlap_area(part, ob.region) > 0.01)
                        return fail("collision",
                                    b.id + ": " + std::string(h > 0 ? "at the bottom of the stroke" : "when loaded") +
                                        " the flange past " + blank.bends[nearest[k]].id + " hits the " + ob.name);
            }
        }

        // Formed bends that cross this one, seen on the plan view at load.
        std::vector<std::pair<double, double>> blocked;
        const Vec2 mid = mul(add(b.p0, b.p1), 0.5);
        for (std::size_t j = 0; j < blank.bends.size(); ++j) {
            if (!formed[j] || static_cast<int>(j) == c) continue;
            const Line& lj = info[j].line;
            if (std::fabs(lj.d.x * in.line.d.y - lj.d.y * in.line.d.x) < 1e-3) continue;  // parallel
            const double moving = dot(sub(mid, lj.o), lj.n) > 0 ? -1.0 : 1.0;
            const double big = 1e5;
            Region half_plane;
            half_plane.outer = {add(lj.o, mul(lj.d, -big)), add(lj.o, mul(lj.d, big)),
                                add(add(lj.o, mul(lj.d, big)), mul(lj.n, moving * big)),
                                add(add(lj.o, mul(lj.d, -big)), mul(lj.n, moving * big))};
            half_plane.outer = geo::ensure_ccw(half_plane.outer);
            Region whole;
            whole.outer = blank.outer;
            const double theta = rad(blank.bends[j].angle);
            double ulo = 1e18, uhi = -1e18, slo = 1e18, shi = -1e18, hmax = 0;
            for (const auto& r : geo::boolean_op(geo::ClipOp::Intersection, {whole}, {half_plane}))
                for (const auto& p : r.outer) {
                    const double s = dot(sub(p, lj.o), lj.n);
                    const Vec2 folded = sub(p, mul(lj.n, s * (1.0 - std::cos(theta))));
                    hmax = std::max(hmax, std::fabs(s) * std::sin(theta));
                    const double u = dot(sub(folded, in.line.o), in.line.d);
                    const double sc = dot(sub(folded, in.line.o), in.line.n);
                    ulo = std::min(ulo, u); uhi = std::max(uhi, u);
                    slo = std::min(slo, sc); shi = std::max(shi, sc);
                }
            if (hmax <= 1e-6) continue;
            if (blank.bends[j].up == b.up) {
                const double hw = punch_half_width(tool, hmax);
                if (shi > -hw && slo < hw) blocked.push_back({ulo, uhi});
            } else if (shi > -tool.die_width / 2 && slo < tool.die_width / 2) {
                return fail("collision", b.id + ": the formed flange of " + blank.bends[j].id +
                                             " hangs into the die");
            }
        }
        json max_punch = nullptr;
        if (!blocked.empty()) {
            const double tol = T / 2.0;
            double left = -1e18, right = 1e18;
            for (const auto& [ulo, uhi] : blocked) {
                if (uhi > tol && ulo < in.line.length - tol)
                    return fail("collision", b.id + ": a formed flange stands over the bend line, "
                                                 "where the punch has to go");
                if (uhi <= tol) left = std::max(left, uhi);
                else right = std::min(right, ulo);
            }
            if (left > -1e17 && right < 1e17) {
                max_punch = round_to(right - left, 0.01);
                warnings.push_back("needs a sectional punch no longer than " +
                                   mm(right - left) +
                                   " mm between the formed flanges");
            } else {
                warnings.push_back("the punch must end at the bend line where formed flanges stand");
            }
        }

        // Back gauge: gauge the shorter side; the distance is the farthest reach of that
        // side from the die centre, with formed flanges as they stand.
        double reach[2];
        for (int k = 0; k < 2; ++k) {
            reach[k] = 0;
            for (const auto& r : ribbon(place(side_pts[k], c, k ? 1 : -1, 0.0), T))
                for (const auto& p : r.outer) reach[k] = std::max(reach[k], std::fabs(p.x));
        }
        int g = (in.hi < -in.lo) ? 1 : 0;
        auto in_range = [&](double x) { return x >= tool.gauge_min - 1e-9 && x <= tool.gauge_max + 1e-9; };
        if (!in_range(reach[g]) && in_range(reach[1 - g])) g = 1 - g;
        if (!in_range(reach[g]))
            warnings.push_back("back gauge distance " + mm(reach[g]) +
                               " mm is outside the gauge range");
        const Vec2 gdir = mul(in.line.n, g ? 1.0 : -1.0);

        const double force_n = 1.33 * uts * in.line.length * T * T / tool.v;
        const double force_kn = force_n / 1000.0;
        if (tool.max_force_kn > 0 && force_kn > tool.max_force_kn)
            return fail("force", b.id + ": needs " + mm(force_kn) +
                                     " kN, more than the press's " +
                                     mm(tool.max_force_kn) + " kN");
        const double air_r = 0.16 * tool.v;
        if (std::fabs(b.inner_radius - air_r) > std::max(0.25 * b.inner_radius, 0.5 * T))
            warnings.push_back("designed inner radius " + mm(b.inner_radius) +
                               " mm differs from the air-bend radius of about " +
                               mm(air_r) +
                               " mm in this die; the flat length assumes the designed radius");

        ev.step = {{"bend_id", b.id},
                   {"feature_id", b.feature_id},
                   {"orientation", b.up ? "up" : "down"},
                   {"angle_deg", b.angle},
                   {"inner_radius", b.inner_radius},
                   {"bend_length", round_to(in.line.length, 0.001)},
                   {"flange_flat", {round_to(-in.lo, 0.001), round_to(in.hi, 0.001)}},
                   {"flange_outside", {round_to(leg_outside(c, -in.lo, -1), 0.001),
                                       round_to(leg_outside(c, in.hi, -1), 0.001)}},
                   {"backgauge", {{"distance", round_to(reach[g], 0.01)},
                                  {"direction", {round_to(gdir.x, 1e-6) + 0.0, round_to(gdir.y, 1e-6) + 0.0}}}},
                   {"force_kn", round_to(force_kn, 0.01)},
                   {"force_tonnes", round_to(force_n / 9806.65, 0.01)},
                   {"max_punch_length", max_punch},
                   {"warnings", warnings}};
        return ev;
    }
};

Path2 profile_from(const json& j, const char* what) {
    Path2 p = path2_from_json(j);
    if (p.size() < 3 || geo::area(p) <= 1e-6)
        throw std::invalid_argument(std::string(what) + ".profile must be a closed outline of 3+ points");
    return p;
}

// Ultimate tensile strength (MPa) by material family when the blank names none.
double assumed_uts(const std::string& material, std::string& family) {
    std::string m = material;
    std::transform(m.begin(), m.end(), m.begin(), [](unsigned char ch) { return std::tolower(ch); });
    struct Row { const char* key; const char* family; double uts; };
    static const Row rows[] = {
        {"stainless", "stainless steel", 620}, {"alum", "aluminium", 310}, {"copper", "copper", 250},
        {"brass", "brass", 370}, {"titan", "titanium", 950}, {"steel", "mild steel", 450}};
    for (const auto& r : rows)
        if (m.find(r.key) != std::string::npos) {
            family = r.family;
            return r.uts;
        }
    family = "mild steel";
    return 450;
}

}  // namespace

json bend_plan(const FlatBlank& blank, const json& options) {
    const json opt = options.is_object() ? options : json::object();
    Planner pl(blank);
    Tooling& t = pl.tool;
    const double T = blank.thickness;
    json warnings = json::array();

    const json punch = opt.value("punch", json::object());
    const json die = opt.value("die", json::object());
    const json press = opt.value("press", json::object());
    t.punch_height = number(punch, "height", t.punch_height);
    t.punch_angle = number(punch, "tip_angle_deg", t.punch_angle);
    t.punch_width = number(punch, "body_width", t.punch_width);
    if (punch.contains("profile")) t.punch_profile = profile_from(punch["profile"], "punch");
    if (!(t.punch_height > 0 && t.punch_width > 0 && t.punch_angle > 0 && t.punch_angle < 180))
        throw std::invalid_argument("punch height/body_width must be > 0 and tip_angle_deg in (0, 180)");
    t.die_angle = number(die, "angle_deg", t.die_angle);
    t.die_height = number(die, "height", t.die_height);
    if (die.contains("profile")) t.die_profile = profile_from(die["profile"], "die");
    t.min_flange_factor = number(opt, "min_flange_factor", t.min_flange_factor);
    t.max_force_kn = number(press, "max_force_kn", 0.0);
    t.max_length = number(press, "max_length", 0.0);
    t.gauge_min = number(press, "backgauge_min", t.gauge_min);
    t.gauge_max = number(press, "backgauge_max", t.gauge_max);
    if (!(t.die_angle > 0 && t.die_angle < 180 && t.die_height > 0 && t.min_flange_factor > 0))
        throw std::invalid_argument("die angle_deg in (0, 180), height and min_flange_factor must be > 0");

    // V opening: given, or the standard size nearest the one whose air-bend radius
    // (0.16 V) matches the sharpest designed radius, kept within 6..12 x T.
    std::string v_rule = "given";
    t.v = number(die, "v_opening", 0.0);
    if (t.v <= 0) {
        double r_min = std::numeric_limits<double>::infinity();
        for (const auto& b : blank.bends) r_min = std::min(r_min, b.inner_radius);
        if (!std::isfinite(r_min)) r_min = T;
        const double target = std::clamp(r_min / 0.16, 6.0 * T, 12.0 * T);
        static const double sizes[] = {4, 6, 8, 10, 12, 16, 20, 25, 32, 40, 50, 63, 80, 100,
                                       125, 160, 200, 250};
        double best = 0;
        for (double s : sizes)
            if (s >= 6.0 * T - 1e-9 && s <= 12.0 * T + 1e-9 &&
                (best == 0 || std::fabs(s - target) < std::fabs(best - target)))
                best = s;
        t.v = best > 0 ? best : round_to(target, 0.5);
        v_rule = best > 0 ? "standard V nearest 0.16 V = inner radius, within 6..12 T"
                          : "0.16 V = inner radius within 6..12 T (no standard size fits)";
    } else if (t.v < 6.0 * T || t.v > 12.0 * T) {
        warnings.push_back("V opening " + mm(t.v) +
                           " mm is outside the usual 6..12 x thickness");
    }
    t.die_width = number(die, "width", 1.6 * t.v + 10.0);
    if (t.die_width < t.v) throw std::invalid_argument("die.width must be at least the V opening");

    std::string uts_source = "blank";
    pl.uts = blank.uts_mpa;
    if (opt.contains("uts_mpa")) {
        pl.uts = number(opt, "uts_mpa", 0.0);
        uts_source = "option";
    }
    if (!(pl.uts > 0)) {
        std::string family;
        pl.uts = assumed_uts(blank.material + " " + blank.cam_material, family);
        uts_source = "assumed " + family;
        warnings.push_back("tensile strength unknown; assumed " + family + " at " +
                           std::to_string(static_cast<int>(pl.uts)) + " MPa for the force estimate");
    }

    const std::size_t n = blank.bends.size();
    pl.info.resize(n);
    json refused = json::array();
    std::vector<bool> usable(n, true);
    for (std::size_t i = 0; i < n; ++i) {
        auto& in = pl.info[i];
        const FlatBend& b = blank.bends[i];
        in.line = line_of(b);
        in.ossb = outside_setback(b.angle, b.inner_radius, T);
        if (!strip_extent(blank.outer, in.line, in.lo, in.hi)) {
            refused.push_back({{"bend_id", b.id}, {"code", "off_blank"},
                               {"reason", b.id + ": the bend line does not cross the blank"}});
            usable[i] = false;
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (!usable[i]) continue;
        auto& in = pl.info[i];
        for (std::size_t j = 0; j < n; ++j) {
            if (j == i || !usable[j]) continue;
            const Line& lj = pl.info[j].line;
            if (std::fabs(lj.d.x * in.line.d.y - lj.d.y * in.line.d.x) >= 1e-3) continue;
            const double u0 = dot(sub(lj.o, in.line.o), in.line.d);
            const double u1 = dot(sub(blank.bends[j].p1, in.line.o), in.line.d);
            if (std::max(u0, u1) <= 1e-6 || std::min(u0, u1) >= in.line.length - 1e-6) continue;
            const double s = dot(sub(lj.o, in.line.o), in.line.n);
            if (std::fabs(s) < 1e-6) continue;
            in.side[s > 0 ? 1 : 0].push_back({static_cast<int>(j), std::fabs(s)});
        }
        for (auto& side : in.side)
            std::sort(side.begin(), side.end(), [](auto& a, auto& b) { return a.second < b.second; });
        in.outside_min = std::min(pl.leg_outside(static_cast<int>(i), -in.lo, -1),
                                  pl.leg_outside(static_cast<int>(i), in.hi, -1));
        const FlatBend& b = blank.bends[i];
        std::string code, reason;
        const double included = 180.0 - b.angle;
        if (included + 1e-9 < t.punch_angle) {
            code = "acute";
            reason = b.id + ": the included angle " + mm(included) +
                     " deg is sharper than the punch tip angle; needs acute or hemming tooling";
        } else if (included + 1e-9 < t.die_angle) {
            code = "acute";
            reason = b.id + ": the included angle " + mm(included) +
                     " deg is sharper than the die angle; needs acute or hemming tooling";
        } else if (in.outside_min + 1e-9 < pl.min_flange()) {
            code = "short_flange";
            reason = b.id + ": flange " + mm(in.outside_min) +
                     " mm is shorter than the die's minimum flange " +
                     mm(pl.min_flange()) + " mm (V " +
                     mm(t.v) + " mm)";
        } else if (t.max_length > 0 && in.line.length > t.max_length + 1e-9) {
            code = "too_long";
            reason = b.id + ": the bend is longer than the press";
        }
        if (!code.empty()) {
            refused.push_back({{"bend_id", b.id}, {"code", code}, {"reason", reason}});
            usable[i] = false;
        }
    }

    // Depth-first search over bend orders, short flanges first and fewer part flips,
    // remembering formed sets that are known dead ends.
    std::vector<int> todo;
    for (std::size_t i = 0; i < n; ++i)
        if (usable[i]) todo.push_back(static_cast<int>(i));
    const int budget = static_cast<int>(number(opt, "max_search", 20000));
    int evaluated = 0;
    bool exhausted = false;
    std::vector<int> order, best;
    std::vector<json> steps, best_steps;
    std::set<std::vector<bool>> dead;
    std::vector<bool> formed(n, false);
    std::function<bool()> dfs = [&]() -> bool {
        if (order.size() == todo.size()) return true;
        if (dead.count(formed)) return false;
        std::vector<int> cand;
        for (int i : todo)
            if (!formed[i]) cand.push_back(i);
        const bool last_up = order.empty() ? true : blank.bends[order.back()].up;
        std::sort(cand.begin(), cand.end(), [&](int a, int b) {
            const double fa = pl.info[a].outside_min, fb = pl.info[b].outside_min;
            if (std::fabs(fa - fb) > 1e-6) return fa < fb;
            const bool flip_a = blank.bends[a].up != last_up, flip_b = blank.bends[b].up != last_up;
            if (flip_a != flip_b) return !flip_a;
            return a < b;
        });
        for (int c : cand) {
            if (evaluated >= budget) {
                exhausted = true;
                return false;
            }
            ++evaluated;
            Planner::Eval ev = pl.evaluate(c, formed);
            if (!ev.ok) continue;
            order.push_back(c);
            steps.push_back(ev.step);
            formed[c] = true;
            if (order.size() > best.size()) {
                best = order;
                best_steps = steps;
            }
            if (dfs()) return true;
            formed[c] = false;
            order.pop_back();
            steps.pop_back();
        }
        dead.insert(formed);
        return false;
    };
    const bool complete = dfs();

    if (!complete) {
        // Explain each bend the best partial order could not place.
        std::vector<bool> placed(n, false);
        for (int i : best) placed[i] = true;
        for (int i : todo) {
            if (placed[i]) continue;
            Planner::Eval ev = pl.evaluate(i, placed);
            json entry = {{"bend_id", blank.bends[i].id}};
            if (!ev.ok) {
                entry["code"] = ev.code;
                entry["reason"] = ev.reason + " (in every order the search tried)";
            } else {
                entry["code"] = exhausted ? "search_limit" : "no_order";
                entry["reason"] = blank.bends[i].id +
                    (exhausted ? ": the order search hit max_search before placing this bend"
                               : ": no order places every bend without a collision");
            }
            refused.push_back(entry);
        }
    }

    json sequence = json::array();
    double max_force = 0;
    for (std::size_t k = 0; k < best_steps.size(); ++k) {
        json s = best_steps[k];
        s["step"] = static_cast<int>(k + 1);
        s["flip"] = k > 0 && s["orientation"] != best_steps[k - 1]["orientation"];
        max_force = std::max(max_force, s["force_kn"].get<double>());
        sequence.push_back(s);
    }
    if (n == 0) warnings.push_back("the blank has no bends");

    return {{"schema", "aicad.bend_plan/1"},
            {"ok", refused.empty()},
            {"thickness", T},
            {"material", blank.material},
            {"uts_mpa", pl.uts},
            {"uts_source", uts_source},
            {"tooling", {{"punch", {{"height", t.punch_height}, {"tip_angle_deg", t.punch_angle},
                                    {"body_width", t.punch_width}, {"custom_profile", !t.punch_profile.empty()}}},
                         {"die", {{"v_opening", t.v}, {"v_rule", v_rule}, {"angle_deg", t.die_angle},
                                  {"width", round_to(t.die_width, 0.01)}, {"height", t.die_height},
                                  {"custom_profile", !t.die_profile.empty()},
                                  {"air_bend_radius", round_to(0.16 * t.v, 0.01)},
                                  {"min_flange", round_to(pl.min_flange(), 0.01)}}},
                         {"min_flange_factor", t.min_flange_factor}}},
            {"sequence", sequence},
            {"refused", refused},
            {"max_force_kn", round_to(max_force, 0.01)},
            {"warnings", warnings},
            {"search", {{"evaluated", evaluated}, {"complete", complete}, {"limit_hit", exhausted}}},
            {"rules", {{"force", "F = 1.33 * UTS * L * T^2 / V (air bending)"},
                       {"v_opening", "6..12 x T, air-bend inner radius about 0.16 x V"},
                       {"min_flange", "outside flange >= min_flange_factor x V"}}}};
}

}  // namespace sheet
}  // namespace cam
}  // namespace chudware
