// Solved-sketch -> OCCT planar faces. See profile.h for the why; this file is the
// faithful C++ port of the loop-detection + even-odd region nesting in
// engine/doc/features/sketch.py (_detect_loops / _orient_ccw / _region_face /
// compute_regions). Tolerances and winding rules mirror the Python reference so
// the C++ pipeline produces the same washer/region behavior as the oracle.
#include "geom/profile.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <GC_MakeArcOfCircle.hxx>
#include <Geom_BezierCurve.hxx>
#include <Geom_BSplineCurve.hxx>
#include <GeomAPI_Interpolate.hxx>
#include <ShapeAnalysis_FreeBounds.hxx>
#include <TColgp_HArray1OfPnt.hxx>
#include <TColStd_Array1OfInteger.hxx>
#include <TColStd_Array1OfReal.hxx>
#include <TColStd_HArray1OfReal.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_HSequenceOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Dir.hxx>
#include <gp_Elips.hxx>
#include <gp_Pnt.hxx>

namespace chudware::geom {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Endpoint-coincidence tolerance — matches sketch.py::_EPS (1e-6). We chain in 2D
// sketch space (the pre-lift coordinates) because that is where the solver works
// and where containment is computed; the lift is an isometry so distances agree.
constexpr double kEps = 1e-6;

// One built edge plus the bookkeeping the loop walk needs: its 2D endpoints (for
// chaining + containment) and whether it is a closed single edge.
struct SketchEdge {
    TopoDS_Edge edge;
    Eigen::Vector2d p_start;  // 2D sketch-space start
    Eigen::Vector2d p_end;    // 2D sketch-space end
    bool closed = false;
    // Exact full-circle params (when type=="circle"). Nesting uses these for area /
    // containment so a circle-in-circle washer is classified without depending on the
    // N-gon sample ring (which can put both centroids at the shared centre and leave
    // ray-cast containment ambiguous at vertices). Geometry stays a true gp_Circ edge.
    bool is_circle = false;
    Eigen::Vector2d circle_center{0, 0};
    double circle_radius = 0.0;
    // 2D sample points to splice into the loop polygon AFTER p_start when this edge
    // is traversed start->end. Curved edges need interior samples for winding,
    // nesting and picking. The next edge or the loop wrap supplies the end.
    std::vector<Eigen::Vector2d> interior;
};

bool near2(const Eigen::Vector2d& a, const Eigen::Vector2d& b) {
    return std::abs(a.x() - b.x()) < kEps && std::abs(a.y() - b.y()) < kEps;
}

// Convert a 2D sketch point to a gp_Pnt lifted onto the plane.
gp_Pnt lift_pnt(const SketchPlane& plane, const Eigen::Vector2d& uv) {
    Eigen::Vector3d w = plane.lift(uv);
    return gp_Pnt(w.x(), w.y(), w.z());
}

gp_Dir to_dir(const Eigen::Vector3d& v) { return gp_Dir(v.x(), v.y(), v.z()); }

// Profiles and Convert Entities share the same OCCT edge, including the
// parameterization used by the sketch solver for trimmed curves.
TopoDS_Edge fitted_edge(const nlohmann::json& ent, const SketchPlane& plane) {
    const auto& type = ent.at("type");
    auto xy = [](const nlohmann::json& p) {
        return Eigen::Vector2d(p.at(0).get<double>(), p.at(1).get<double>());
    };
    if (type == "ellipse" || type == "ellipse_arc") {
        double rx = ent.at("rx"), ry = ent.at("ry");
        if (rx <= kEps || ry <= kEps) return {};
        double rotation = ent.value("rot", 0.0) * kPi / 180.0;
        double shift = 0.0;
        // OCCT requires the first axis to be major. Preserve trim parameters
        // by rotating the frame and subtracting the same angle from each end.
        if (rx < ry) { std::swap(rx, ry); rotation += kPi / 2; shift = -kPi / 2; }
        const Eigen::Vector3d x = plane.uAxis * std::cos(rotation) + plane.vAxis * std::sin(rotation);
        const gp_Ax2 axes(lift_pnt(plane, xy(ent.at("center"))), to_dir(plane.normal), to_dir(x));
        const gp_Elips ellipse(axes, rx, ry);
        if (type == "ellipse") return BRepBuilderAPI_MakeEdge(ellipse).Edge();
        const double a0 = ent.at("a0"), a1 = ent.at("a1");
        const double start = std::remainder(a0, 360.0) * kPi / 180.0 + shift;
        double span = std::fmod(a1 - a0, 360.0);
        if (span <= 0) span += 360.0;
        return BRepBuilderAPI_MakeEdge(ellipse, start, start + span * kPi / 180.0).Edge();
    }
    if (type == "style_spline") {
        const auto& points = ent.at("points");
        const int n = static_cast<int>(points.size());
        if (n < 2) return {};
        const int degree = std::min(3, n - 1), spans = n - degree;
        TColgp_Array1OfPnt poles(1, n);
        for (int i = 1; i <= n; ++i) poles(i) = lift_pnt(plane, xy(points.at(i - 1)));
        TColStd_Array1OfReal knots(1, spans + 1);
        TColStd_Array1OfInteger mults(1, spans + 1);
        for (int i = 1; i <= spans + 1; ++i) {
            knots(i) = double(i - 1) / spans;
            mults(i) = i == 1 || i == spans + 1 ? degree + 1 : 1;
        }
        return BRepBuilderAPI_MakeEdge(new Geom_BSplineCurve(poles, knots, mults, degree)).Edge();
    }
    TColgp_Array1OfPnt poles(1, 3);
    if (type == "conic") {
        const double rho = std::clamp(ent.value("rho", 0.5), 1e-6, 1.0 - 1e-6);
        poles(1) = lift_pnt(plane, xy(ent.at("p0")));
        poles(2) = lift_pnt(plane, xy(ent.at("apex")));
        poles(3) = lift_pnt(plane, xy(ent.at("p1")));
        TColStd_Array1OfReal weights(1, 3);
        weights(1) = weights(3) = 1.0;
        weights(2) = rho / (1.0 - rho);
        return BRepBuilderAPI_MakeEdge(new Geom_BezierCurve(poles, weights)).Edge();
    }
    const Eigen::Vector2d vertex = xy(ent.at("vertex"));
    const Eigen::Vector2d axis = xy(ent.at("focus")) - vertex;
    const double focal = axis.norm();
    if (focal <= 1e-12) return {};
    const Eigen::Vector2d u = axis / focal, v(-u.y(), u.x());
    const double t0 = ent.at("t0"), t1 = ent.at("t1");
    const Eigen::Vector2d a = vertex + u * (t0 * t0 / (4 * focal)) + v * t0;
    const Eigen::Vector2d b = vertex + u * (t1 * t1 / (4 * focal)) + v * t1;
    poles(1) = lift_pnt(plane, a);
    poles(2) = lift_pnt(plane, a + (t1 - t0) * 0.5 * (u * (t0 / (2 * focal)) + v));
    poles(3) = lift_pnt(plane, b);
    return BRepBuilderAPI_MakeEdge(new Geom_BezierCurve(poles)).Edge();
}

// Build the OCCT edge for one solved entity, recording its 2D endpoints. Returns
// false (and leaves out untouched) if the entity is construction, an unsupported
// type, or fails to build a valid edge — the caller simply skips it.
bool build_edge(const nlohmann::json& ent, const SketchPlane& plane,
                SketchEdge& out) {
    if (!ent.is_object() || !ent.contains("type")) return false;
    if (ent.value("construction", false)) return false;  // never part of a profile
    const std::string t = ent["type"];

    try {
        if (t == "line") {
            Eigen::Vector2d a(ent["p1"][0], ent["p1"][1]);
            Eigen::Vector2d b(ent["p2"][0], ent["p2"][1]);
            if (near2(a, b)) return false;  // degenerate zero-length line
            BRepBuilderAPI_MakeEdge mk(lift_pnt(plane, a), lift_pnt(plane, b));
            if (!mk.IsDone()) return false;
            out.edge = mk.Edge();
            out.p_start = a;
            out.p_end = b;
            out.closed = false;
            return true;
        }
        if (t == "circle") {
            Eigen::Vector2d c(ent["center"][0], ent["center"][1]);
            double r = ent["radius"];
            if (r <= kEps) return false;
            // gp_Ax2: location = 3D center, main dir = plane normal, x dir = uAxis.
            gp_Ax2 ax(lift_pnt(plane, c), to_dir(plane.normal), to_dir(plane.uAxis));
            BRepBuilderAPI_MakeEdge mk(gp_Circ(ax, r));
            if (!mk.IsDone()) return false;
            out.edge = mk.Edge();
            // Exact circle params for nesting (area = pi r^2, containment by radii).
            // Ring samples provide orientation, mixed-loop containment and picking.
            // The face itself keeps the exact gp_Circ edge.
            out.is_circle = true;
            out.circle_center = c;
            out.circle_radius = r;
            constexpr int kCircleSamples = 64;
            out.interior.clear();
            out.interior.reserve(static_cast<size_t>(kCircleSamples - 1));
            for (int i = 0; i < kCircleSamples; ++i) {
                double a = 2.0 * kPi * i / kCircleSamples;
                Eigen::Vector2d p(c.x() + r * std::cos(a), c.y() + r * std::sin(a));
                if (i == 0) out.p_start = p;
                else out.interior.push_back(p);
            }
            out.p_end = out.p_start;
            out.closed = true;
            return true;
        }
        if (t == "ellipse" || t == "ellipse_arc" || t == "parabola" ||
            t == "conic" || t == "style_spline") {
            out.edge = fitted_edge(ent, plane);
            if (out.edge.IsNull()) return false;
            const BRepAdaptor_Curve curve(out.edge);
            const double a = curve.FirstParameter(), b = curve.LastParameter();
            auto at = [&](double t) {
                const auto p = curve.Value(t);
                return plane.project({p.X(), p.Y(), p.Z()});
            };
            out.p_start = at(a);
            out.p_end = at(b);
            out.closed = near2(out.p_start, out.p_end);
            constexpr int samples = 64;
            out.interior.reserve(samples - 1);
            for (int i = 1; i < samples; ++i)
                out.interior.push_back(at(a + (b - a) * i / samples));
            return true;
        }
        if (t == "arc") {
            Eigen::Vector2d c(ent["center"][0], ent["center"][1]);
            double r = ent["radius"];
            if (r <= kEps) return false;
            // Arc angles are DEGREES (matching the entity store + the sketch solver in
            // sketch_geom.cpp + build123d Edge.make_circle), NOT radians. `ccw` selects
            // the sweep direction: GC_MakeArcOfCircle(circ, a1, a2, true) always sweeps
            // CCW from a1 to a2, so a CW arc is the CCW arc of the SWAPPED angles. This
            // mirrors document.cpp::weld_member exactly and honors `ccw` so e.g.
            // {start:180,end:90,ccw:false} is the 90 deg minor arc while ccw:true is the
            // 270 deg major arc (Bug N-2 — `ccw` was previously ignored, and the angles
            // were wrongly read as radians).
            double sa = ent["start"];  // degrees
            double ea = ent["end"];    // degrees
            if (std::abs(ea - sa) < 1e-9) return false;  // degenerate (no span)
            const bool ccw = ent.value("ccw", true);
            const double DEG = kPi / 180.0;
            double a1 = (ccw ? sa : ea) * DEG;
            double a2 = (ccw ? ea : sa) * DEG;
            gp_Ax2 ax(lift_pnt(plane, c), to_dir(plane.normal), to_dir(plane.uAxis));
            GC_MakeArcOfCircle mkarc(gp_Circ(ax, r), a1, a2, Standard_True);  // CCW
            if (!mkarc.IsDone()) return false;
            BRepBuilderAPI_MakeEdge mk(mkarc.Value());
            if (!mk.IsDone()) return false;
            out.edge = mk.Edge();
            // 2D endpoints (for chaining/containment) are the AS-DRAWN start/end points
            // in degrees, so they coincide with adjacent line endpoints in a path.
            auto on = [&](double deg) {
                double a = deg * DEG;
                return Eigen::Vector2d(c.x() + r * std::cos(a), c.y() + r * std::sin(a));
            };
            out.p_start = on(sa);
            out.p_end = on(ea);
            if (!ccw) out.edge.Reverse();
            out.closed = near2(out.p_start, out.p_end);
            double sweep = std::fmod(ccw ? ea - sa : sa - ea, 360.0);
            if (sweep <= 0.0) sweep += 360.0;
            if (!ccw) sweep = -sweep;
            constexpr int samples = 16;
            out.interior.reserve(samples - 1);
            for (int i = 1; i < samples; ++i)
                out.interior.push_back(on(sa + sweep * i / samples));
            return true;
        }
        if (t == "spline" || t == "eq_curve") {
            std::vector<Eigen::Vector2d> pts2d;
            bool selfClosed = false;
            out.edge = sketch_spline_edge(ent, plane, pts2d, selfClosed);
            if (out.edge.IsNull()) return false;
            out.p_start = pts2d.front();
            out.p_end   = selfClosed ? pts2d.front() : pts2d.back();
            out.closed  = selfClosed;
            // Polygon contribution after the start vertex (see SketchEdge::interior).
            out.interior.assign(pts2d.begin() + 1,
                                selfClosed ? pts2d.end() : pts2d.end() - 1);
            return true;
        }
    } catch (...) {
        return false;  // malformed param dict / OCCT throw — skip this entity
    }
    return false;
}

// Entity types that never contribute profile edges by design (reference geometry).
bool is_non_profile_type(const std::string& t) { return t == "point" || t == "text"; }

// Append the profile edges for one solved entity. Slots and arc slots expand into
// their outline (2 lines + 2 semicircular caps) so a slot-only sketch is a closed
// profile; everything else maps 1:1 through build_edge. Entity types that yield no
// edge and are not construction/reference are recorded in `ignored`.
void append_entity_edges(const nlohmann::json& ent, const SketchPlane& plane,
                         std::vector<SketchEdge>& out,
                         std::set<std::string>* ignored = nullptr) {
    if (!ent.is_object() || !ent.contains("type") || !ent["type"].is_string()) return;
    if (ent.value("construction", false)) return;
    const std::string t = ent["type"];
    using nlohmann::json;
    std::vector<json> parts;
    try {
        const double DEG = 180.0 / kPi;
        auto line = [](Eigen::Vector2d a, Eigen::Vector2d b) {
            return json{{"type", "line"}, {"p1", json::array({a.x(), a.y()})},
                        {"p2", json::array({b.x(), b.y()})}};
        };
        auto arc = [](Eigen::Vector2d c, double r, double sa, double ea) {
            return json{{"type", "arc"}, {"center", json::array({c.x(), c.y()})},
                        {"radius", r}, {"start", sa}, {"end", ea}, {"ccw", true}};
        };
        if (t == "slot") {
            // Solver convention (sketch.cpp): p1/p2 are the cap-centre ends, width the
            // full slot width, so caps are semicircles of radius width/2.
            Eigen::Vector2d p1(ent["p1"][0], ent["p1"][1]), p2(ent["p2"][0], ent["p2"][1]);
            const double r = std::abs(ent["width"].get<double>()) / 2.0;
            if (r <= kEps || near2(p1, p2)) {
                if (ignored) ignored->insert(t);
                return;
            }
            const Eigen::Vector2d d = (p2 - p1).normalized();
            const Eigen::Vector2d n(-d.y(), d.x());
            const double th = std::atan2(d.y(), d.x()) * DEG;
            parts.push_back(line(p1 + r * n, p2 + r * n));
            parts.push_back(arc(p2, r, th - 90.0, th + 90.0));
            parts.push_back(line(p2 - r * n, p1 - r * n));
            parts.push_back(arc(p1, r, th + 90.0, th + 270.0));
        } else if (t == "arc_slot") {
            // Spine arc (centre, radius, a0..a1 degrees, CCW) swept by `width`; ends are
            // semicircular caps of radius width/2 centred on the spine endpoints.
            Eigen::Vector2d c(ent["center"][0], ent["center"][1]);
            const double R = ent["radius"].get<double>();
            const double a0 = ent["a0"].get<double>();
            double a1 = ent["a1"].get<double>();
            const double r = std::abs(ent["width"].get<double>()) / 2.0;
            if (a1 <= a0) a1 += 360.0 * (std::floor((a0 - a1) / 360.0) + 1.0);
            if (!std::isfinite(a0) || !std::isfinite(a1) || r <= kEps || R - r <= kEps) {
                if (ignored) ignored->insert(t);
                return;
            }
            auto at = [&](double rad, double deg) {
                return Eigen::Vector2d(c.x() + rad * std::cos(deg / DEG),
                                       c.y() + rad * std::sin(deg / DEG));
            };
            parts.push_back(arc(c, R + r, a0, a1));
            parts.push_back(arc(at(R, a1), r, a1, a1 + 180.0));
            parts.push_back(arc(c, R - r, a0, a1));
            parts.push_back(arc(at(R, a0), r, a0 + 180.0, a0 + 360.0));
        }
    } catch (...) {
        if (ignored) ignored->insert(t);
        return;
    }
    if (parts.empty()) {
        SketchEdge se;
        if (build_edge(ent, plane, se)) out.push_back(std::move(se));
        else if (t == "eq_curve")
            throw std::runtime_error("equation curve could not be interpolated");
        else if (ignored && !is_non_profile_type(t) &&
                 t != "line" && t != "circle" && t != "arc" && t != "spline")
            ignored->insert(t);
        return;
    }
    for (const json& p : parts) {
        SketchEdge se;
        if (build_edge(p, plane, se)) out.push_back(std::move(se));
    }
}

// A sketch whose only geometry is of types the profile builder cannot turn into
// edges would otherwise surface as a misleading "no closed face"; name the types.
void throw_if_ignored(const std::set<std::string>& ignored) {
    if (ignored.empty()) return;
    std::string names;
    for (const auto& n : ignored) names += (names.empty() ? "" : ", ") + n;
    throw std::runtime_error("profile sketch contains only unsupported entity types (" +
                             names + "); these are ignored when building a profile");
}

// One detected closed loop: the edges in head-to-tail order (reversed where the
// walk matched an edge by its end) plus the ordered 2D polyline of loop-corner
// points used for area / containment tests. Full-circle loops also keep exact
// centre/radius so nesting is analytic (circle-in-circle washer).
struct Loop {
    std::vector<TopoDS_Edge> edges;
    std::vector<Eigen::Vector2d> poly;  // ordered loop corners (2D)
    bool is_circle = false;
    Eigen::Vector2d circle_center{0, 0};
    double circle_radius = 0.0;
};

// Port of sketch.py::_detect_loops. Circles become one-edge loops immediately;
// open edges chain by endpoint proximity with reversal tracking; open (non-
// closing) chains are discarded. We also accumulate each loop's 2D polyline.
std::vector<Loop> detect_loops(const std::vector<SketchEdge>& edges) {
    std::vector<Loop> loops;
    const size_t n = edges.size();
    std::vector<bool> used(n, false);

    // Closed single edges (circles / self-closing splines) -> immediate one-edge loops.
    // Circles carry exact centre/radius + a sampled boundary ring in `interior`; self-
    // closing splines carry their through-points. The polygon drives shoelace area +
    // nesting for non-circle loops; exact circle params drive circle-vs-circle.
    for (size_t i = 0; i < n; ++i) {
        if (!edges[i].closed) continue;
        used[i] = true;
        Loop lp;
        lp.edges.push_back(edges[i].edge);
        if (edges[i].is_circle) {
            lp.is_circle = true;
            lp.circle_center = edges[i].circle_center;
            lp.circle_radius = edges[i].circle_radius;
        }
        if (!edges[i].interior.empty()) {
            // Closed curve with samples: ring = start + interior (circle N-1 samples
            // after the first station, or spline through-points after the first).
            lp.poly.push_back(edges[i].p_start);
            for (const auto& q : edges[i].interior) lp.poly.push_back(q);
        } else {
            // Degenerate closed edge with no samples — emit a tiny CCW square so the
            // loop is still well-formed. Circles always sample now; this is a last resort.
            const Eigen::Vector2d& c = edges[i].p_start;
            const double e = kEps;
            lp.poly = {{c.x() - e, c.y() - e},
                       {c.x() + e, c.y() - e},
                       {c.x() + e, c.y() + e},
                       {c.x() - e, c.y() + e}};
        }
        loops.push_back(std::move(lp));
    }

    // Walk chains for the open edges.
    for (size_t start = 0; start < n; ++start) {
        if (used[start]) continue;
        struct Step { size_t idx; bool rev; };
        std::vector<Step> chain{{start, false}};
        used[start] = true;
        const Eigen::Vector2d head = edges[start].p_start;
        Eigen::Vector2d tip = edges[start].p_end;
        bool closed = false;

        while (true) {
            long found = -1;
            bool found_rev = false;
            for (size_t j = 0; j < n; ++j) {
                if (used[j]) continue;
                if (near2(edges[j].p_start, tip)) { found = (long)j; found_rev = false; break; }
                if (near2(edges[j].p_end, tip))   { found = (long)j; found_rev = true;  break; }
            }
            if (found < 0) break;
            chain.push_back({(size_t)found, found_rev});
            used[found] = true;
            // Advance the tip to the FAR end of the appended edge.
            tip = found_rev ? edges[found].p_start : edges[found].p_end;
            if (near2(tip, head)) { closed = true; break; }
        }

        if (!closed) continue;  // open chain — discard (sketch.py does the same)

        Loop lp;
        for (const Step& s : chain) {
            const SketchEdge& se = edges[s.idx];
            TopoDS_Edge e = se.edge;
            if (s.rev) e = TopoDS::Edge(e.Reversed());
            lp.edges.push_back(e);
            // Loop polyline: the START point of each edge in head-to-tail order, then any
            // curved-edge interior samples (in walk order) so a spline edge contributes its
            // real shape to the area/containment polygon.
            lp.poly.push_back(s.rev ? se.p_end : se.p_start);
            if (!se.interior.empty()) {
                if (s.rev)
                    for (auto it = se.interior.rbegin(); it != se.interior.rend(); ++it)
                        lp.poly.push_back(*it);
                else
                    for (const auto& q : se.interior) lp.poly.push_back(q);
            }
        }
        loops.push_back(std::move(lp));
    }

    return loops;
}

// Shoelace signed area of a closed 2D polyline (port of _poly_area_centroid's
// area half). CCW (mathematically positive) loops have positive area.
double signed_area(const std::vector<Eigen::Vector2d>& p) {
    const size_t n = p.size();
    if (n < 3) return 0.0;
    double a = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const Eigen::Vector2d& p0 = p[i];
        const Eigen::Vector2d& p1 = p[(i + 1) % n];
        a += p0.x() * p1.y() - p1.x() * p0.y();
    }
    return 0.5 * a;
}

// Representative interior-ish point for containment: the polygon centroid (matches
// the cents[] used by compute_regions for parent assignment).
Eigen::Vector2d poly_centroid(const std::vector<Eigen::Vector2d>& p) {
    const size_t n = p.size();
    Eigen::Vector2d mean(0, 0);
    for (const auto& q : p) mean += q;
    if (n) mean /= double(n);
    double a = signed_area(p);
    if (n < 3 || std::abs(a) < 1e-12) return mean;  // degenerate -> arithmetic mean
    double cx = 0, cy = 0;
    for (size_t i = 0; i < n; ++i) {
        const Eigen::Vector2d& p0 = p[i];
        const Eigen::Vector2d& p1 = p[(i + 1) % n];
        double cross = p0.x() * p1.y() - p1.x() * p0.y();
        cx += (p0.x() + p1.x()) * cross;
        cy += (p0.y() + p1.y()) * cross;
    }
    return {cx / (6.0 * a), cy / (6.0 * a)};
}

// Ray-casting point-in-polygon (port of _point_in_poly).
bool point_in_poly(const Eigen::Vector2d& pt, const std::vector<Eigen::Vector2d>& poly) {
    const size_t n = poly.size();
    if (n < 3) return false;
    bool inside = false;
    size_t j = n - 1;
    for (size_t i = 0; i < n; ++i) {
        double xi = poly[i].x(), yi = poly[i].y();
        double xj = poly[j].x(), yj = poly[j].y();
        if (((yi > pt.y()) != (yj > pt.y())) &&
            (pt.x() < (xj - xi) * (pt.y() - yi) / (yj - yi + 1e-30) + xi)) {
            inside = !inside;
        }
        j = i;
    }
    return inside;
}

// Loop area for nesting: exact pi r^2 for full circles, shoelace otherwise.
double loop_area(const Loop& lp) {
    if (lp.is_circle && lp.circle_radius > kEps)
        return kPi * lp.circle_radius * lp.circle_radius;
    return std::abs(signed_area(lp.poly));
}

// Representative interior point: circle centre, else polygon centroid.
Eigen::Vector2d loop_centroid(const Loop& lp) {
    if (lp.is_circle) return lp.circle_center;
    return poly_centroid(lp.poly);
}

// Does loop `outer` strictly contain the representative point of `inner`?
// Circle-in-circle uses radii (inner fully inside outer when centres are close enough
// that |c_i - c_o| + r_i < r_o). Mixed/poly cases fall back to point-in-poly.
bool loop_contains(const Loop& outer, const Loop& inner) {
    if (outer.is_circle && outer.circle_radius > kEps) {
        if (inner.is_circle && inner.circle_radius > kEps) {
            const double dx = inner.circle_center.x() - outer.circle_center.x();
            const double dy = inner.circle_center.y() - outer.circle_center.y();
            const double d = std::sqrt(dx * dx + dy * dy);
            // Strict containment: inner disc fully inside outer (positive wall thickness).
            return d + inner.circle_radius < outer.circle_radius - kEps;
        }
        const Eigen::Vector2d c = loop_centroid(inner);
        const double dx = c.x() - outer.circle_center.x();
        const double dy = c.y() - outer.circle_center.y();
        return (dx * dx + dy * dy) < outer.circle_radius * outer.circle_radius;
    }
    return point_in_poly(loop_centroid(inner), outer.poly);
}

// Do two 2D segments intersect (crossing OR merely touching)? Touching counts: two
// rectangles that share an edge extrude into ONE connected solid.
bool segments_touch(const Eigen::Vector2d& a1, const Eigen::Vector2d& a2,
                    const Eigen::Vector2d& b1, const Eigen::Vector2d& b2) {
    auto cross = [](const Eigen::Vector2d& u, const Eigen::Vector2d& v) {
        return u.x() * v.y() - u.y() * v.x();
    };
    const Eigen::Vector2d r = a2 - a1, s = b2 - b1, d = b1 - a1;
    const double denom = cross(r, s);
    if (std::abs(denom) <= kEps * kEps) {
        // Parallel. Collinear (and overlapping in the 1D parameter range) => touching;
        // strictly parallel-but-offset => no.
        const double rr = r.dot(r);
        if (rr <= kEps * kEps) return false;
        if (std::abs(cross(d, r)) > kEps * std::sqrt(rr)) return false;
        double t0 = d.dot(r) / rr, t1 = (d + s).dot(r) / rr;
        if (t0 > t1) std::swap(t0, t1);
        return t1 >= -kEps && t0 <= 1.0 + kEps;
    }
    const double t = cross(d, s) / denom, u = cross(d, r) / denom;
    return t >= -kEps && t <= 1.0 + kEps && u >= -kEps && u <= 1.0 + kEps;
}

// Do two sibling loops share material — do their filled footprints overlap, touch,
// or nest? Boundary intersection catches overlap/touching; the containment fallback
// catches one loop wholly inside the other with no boundary contact.
bool loops_share_material(const Loop& a, const Loop& b) {
    const std::vector<Eigen::Vector2d>& A = a.poly;
    const std::vector<Eigen::Vector2d>& B = b.poly;
    if (A.size() >= 2 && B.size() >= 2) {
        for (size_t i = 0; i < A.size(); ++i) {
            const Eigen::Vector2d& a1 = A[i];
            const Eigen::Vector2d& a2 = A[(i + 1) % A.size()];
            for (size_t j = 0; j < B.size(); ++j)
                if (segments_touch(a1, a2, B[j], B[(j + 1) % B.size()])) return true;
        }
    }
    return loop_contains(a, b) || loop_contains(b, a);
}

// even-odd nesting: parent = smallest-area enclosing loop; depth = # of enclosers.
void nest_loops(const std::vector<Loop>& loops, std::vector<int>& parent, std::vector<int>& depth) {
    const size_t n = loops.size();
    std::vector<double> area(n);
    parent.assign(n, -1);
    depth.assign(n, 0);
    for (size_t i = 0; i < n; ++i) area[i] = loop_area(loops[i]);
    for (size_t i = 0; i < n; ++i) {
        double best_area = 0.0;
        int best = -1;
        for (size_t j = 0; j < n; ++j) {
            if (i == j || area[j] <= area[i]) continue;
            if (loop_contains(loops[j], loops[i])) {
                depth[i]++;
                if (best < 0 || area[j] < best_area) {
                    best_area = area[j];
                    best = (int)j;
                }
            }
        }
        parent[i] = best;
    }
}

// Build a wire from a loop's edges. Returns an empty (null) wire on failure.
TopoDS_Wire make_wire(const std::vector<TopoDS_Edge>& edges) {
    if (edges.empty()) return TopoDS_Wire();
    // Strict head-to-tail build first (exact; preserves the authored edge order). An edge
    // that does not join the wire so far is refused but does not stop later ones, so the
    // result counts only if it kept every edge (a closed loop authored out of order).
    {
        BRepBuilderAPI_MakeWire mk;
        for (const TopoDS_Edge& e : edges) mk.Add(e);
        if (mk.IsDone()) {
            size_t kept = 0;
            for (TopExp_Explorer ex(mk.Wire(), TopAbs_EDGE); ex.More(); ex.Next()) ++kept;
            if (kept == edges.size()) return mk.Wire();
        }
    }
    // Tolerant fallback (Bug N-3): a path that MIXES line + arc edges can leave a
    // float-noise gap between an analytic line endpoint and a trig-computed arc
    // endpoint that the strict builder refuses to bridge. Sew the edges into wires
    // with a real connection tolerance; accept only a single connected wire (a
    // genuinely broken path yields >1 wire and is reported as "no wire" upstream).
    Handle(TopTools_HSequenceOfShape) in = new TopTools_HSequenceOfShape();
    for (const TopoDS_Edge& e : edges) in->Append(e);
    Handle(TopTools_HSequenceOfShape) wires;
    ShapeAnalysis_FreeBounds::ConnectEdgesToWires(in, 1.0e-4, Standard_False, wires);
    if (!wires.IsNull() && wires->Length() == 1) {
        const TopoDS_Shape& w = wires->Value(1);
        if (!w.IsNull() && w.ShapeType() == TopAbs_WIRE) return TopoDS::Wire(w);
    }
    return TopoDS_Wire();
}

// Keep the same boundaries, winding and nesting for the whole sketch,
// connected-material hints and individual region picks.
struct ProfileLoops {
    std::vector<Loop> loops;
    std::vector<int> parent, depth;
    std::vector<std::vector<size_t>> children;

    ProfileLoops(const nlohmann::json& entities, const SketchPlane& plane, bool require_supported) {
        if (!entities.is_object()) return;
        std::vector<SketchEdge> edges;
        std::set<std::string> ignored;
        for (const auto& ent : entities)
            append_entity_edges(ent, plane, edges, require_supported ? &ignored : nullptr);
        if (edges.empty() && require_supported) throw_if_ignored(ignored);
        loops = detect_loops(edges);
        nest_loops(loops, parent, depth);
        children.resize(loops.size());
        for (size_t i = 0; i < parent.size(); ++i)
            if (parent[i] >= 0) children[parent[i]].push_back(i);
    }

    TopoDS_Wire wire_ccw(size_t i) const {
        TopoDS_Wire wire = make_wire(loops[i].edges);
        if (!wire.IsNull() && signed_area(loops[i].poly) < 0.0) wire.Reverse();
        return wire;
    }

    TopoDS_Face face(size_t i) const {
        const TopoDS_Wire outer = wire_ccw(i);
        if (outer.IsNull()) return {};
        BRepBuilderAPI_MakeFace mf(outer, /*OnlyPlane=*/true);
        if (!mf.IsDone()) return {};
        for (size_t j : children[i]) {
            TopoDS_Wire hole = wire_ccw(j);
            if (hole.IsNull()) return {};
            hole.Reverse();
            mf.Add(hole);
        }
        return mf.IsDone() ? mf.Face() : TopoDS_Face();
    }
};

}  // namespace

TopoDS_Edge sketch_spline_edge(const nlohmann::json& entity, const SketchPlane& plane,
                               std::vector<Eigen::Vector2d>& points, bool& closed) {
    const bool equation = entity.at("type") == "eq_curve";
    const auto& samples = entity.at(equation ? "samples" : "points");
    if (!samples.is_array()) return {};
    points.clear();
    std::vector<double> parameters;
    for (size_t i = 0; i < samples.size(); ++i) {
        const auto& q = samples[i];
        if (!q.is_array() || q.size() < 2) continue;
        Eigen::Vector2d p(q[0].get<double>(), q[1].get<double>());
        if (!points.empty() && near2(points.back(), p)) continue;
        points.push_back(p);
        if (equation) parameters.push_back(static_cast<double>(i));
    }
    if (points.size() < 2) return {};
    closed = points.size() >= 4 && near2(points.front(), points.back());
    if (closed) points.pop_back();  // periodic interpolation keeps the closing parameter
    const int n = static_cast<int>(points.size());
    Handle(TColgp_HArray1OfPnt) arr = new TColgp_HArray1OfPnt(1, n);
    for (int i = 0; i < n; ++i) arr->SetValue(i + 1, lift_pnt(plane, points[i]));

    // Equation samples are uniform in x or t. Preserve that parameterization
    // even for a decreasing interval. Chord-length knots distort the integration
    // of eccentric curves when an extrusion's mass properties are evaluated.
    Handle(TColStd_HArray1OfReal) knots;
    if (equation) {
        knots = new TColStd_HArray1OfReal(1, static_cast<int>(parameters.size()));
        for (int i = 1; i <= knots->Length(); ++i) knots->SetValue(i, parameters[i - 1]);
    }
    auto interp = equation ? GeomAPI_Interpolate(arr, knots, closed, kEps)
                           : GeomAPI_Interpolate(arr, closed, kEps);
    interp.Perform();
    if (!interp.IsDone() || interp.Curve().IsNull()) return {};
    BRepBuilderAPI_MakeEdge mk(interp.Curve());
    return mk.IsDone() ? mk.Edge() : TopoDS_Edge();
}

std::vector<TopoDS_Face> faces_from_solved_sketch(
    const nlohmann::json& solved_entities, const SketchPlane& plane) {
    ProfileLoops profile(solved_entities, plane, /*require_supported=*/true);
    std::vector<TopoDS_Face> faces;
    for (size_t i = 0; i < profile.loops.size(); ++i) {
        if (profile.depth[i] % 2 != 0) continue;
        const auto face = profile.face(i);
        if (!face.IsNull()) faces.push_back(face);
    }
    return faces;
}

std::vector<TopoDS_Face> all_region_faces_from_solved_sketch(
    const nlohmann::json& solved_entities, const SketchPlane& plane,
    std::vector<SketchRegionContours>* contours) {
    if (contours) contours->clear();
    ProfileLoops profile(solved_entities, plane, /*require_supported=*/false);
    std::vector<TopoDS_Face> faces;
    for (size_t i = 0; i < profile.loops.size(); ++i) {
        const auto face = profile.face(i);
        if (face.IsNull()) continue;
        faces.push_back(face);
        if (contours) {
            auto& boundary = contours->emplace_back();
            boundary.outer = profile.loops[i].poly;
            boundary.depth = profile.depth[i];
            for (size_t j : profile.children[i])
                boundary.holes.push_back(profile.loops[j].poly);
        }
    }
    return faces;
}

std::vector<std::vector<TopoDS_Face>> connected_material_regions(
    const nlohmann::json& solved_entities, const SketchPlane& plane) {
    ProfileLoops profile(solved_entities, plane, /*require_supported=*/false);
    std::vector<size_t> outers;
    for (size_t i = 0; i < profile.loops.size(); ++i)
        if (profile.depth[i] % 2 == 0) outers.push_back(i);

    // Union-find over the material loops; representative = lowest member slot, so
    // group order follows the lowest member loop index.
    std::vector<size_t> uf(outers.size());
    for (size_t k = 0; k < uf.size(); ++k) uf[k] = k;
    auto find = [&](size_t k) {
        while (uf[k] != k) { uf[k] = uf[uf[k]]; k = uf[k]; }
        return k;
    };
    for (size_t k = 0; k < outers.size(); ++k)
        for (size_t m = k + 1; m < outers.size(); ++m) {
            if (find(k) == find(m)) continue;
            // An even-depth island is separated from its ancestor by a void.
            if (profile.parent[outers[k]] != profile.parent[outers[m]]) continue;
            if (loops_share_material(profile.loops[outers[k]], profile.loops[outers[m]])) {
                const size_t rk = find(k), rm = find(m);
                uf[std::max(rk, rm)] = std::min(rk, rm);
            }
        }

    // One group per representative, in ascending representative order.
    std::vector<std::vector<TopoDS_Face>> groups;
    for (size_t rep = 0; rep < outers.size(); ++rep) {
        if (find(rep) != rep) continue;
        std::vector<TopoDS_Face> faces;
        for (size_t k = rep; k < outers.size(); ++k) {
            if (find(k) != rep) continue;
            const auto face = profile.face(outers[k]);
            if (!face.IsNull()) faces.push_back(face);
        }
        if (!faces.empty()) groups.push_back(std::move(faces));
    }
    return groups;
}

TopoDS_Wire wire_from_solved_sketch(
    const nlohmann::json& solved_entities, const SketchPlane& plane) {
    if (!solved_entities.is_object()) return TopoDS_Wire();
    std::vector<TopoDS_Edge> edges;
    std::set<std::string> ignored;
    for (auto it = solved_entities.begin(); it != solved_entities.end(); ++it) {
        std::vector<SketchEdge> ses;
        append_entity_edges(it.value(), plane, ses, &ignored);
        for (auto& se : ses) edges.push_back(se.edge);
    }
    if (edges.empty()) throw_if_ignored(ignored);
    if (edges.empty()) return TopoDS_Wire();
    return make_wire(edges);  // connects head-to-tail in entity order (open or closed)
}

}  // namespace chudware::geom
