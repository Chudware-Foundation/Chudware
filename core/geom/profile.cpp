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

#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <GC_MakeArcOfCircle.hxx>
#include <Geom_BSplineCurve.hxx>
#include <GeomAPI_Interpolate.hxx>
#include <ShapeAnalysis_FreeBounds.hxx>
#include <TColgp_HArray1OfPnt.hxx>
#include <TColStd_HArray1OfReal.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_HSequenceOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>

namespace chudware::geom {

namespace {

constexpr double kPi = 3.14159265358979323846;

// Endpoint-coincidence tolerance — matches sketch.py::_EPS (1e-6). We chain in 2D
// sketch space (the pre-lift coordinates) because that is where the solver works
// and where containment is computed; the lift is an isometry so distances agree.
constexpr double kEps = 1e-6;

// One built edge plus the bookkeeping the loop walk needs: its 2D endpoints (for
// chaining + containment) and whether it is a closed single edge (a circle).
struct SketchEdge {
    TopoDS_Edge edge;
    Eigen::Vector2d p_start;  // 2D sketch-space start
    Eigen::Vector2d p_end;    // 2D sketch-space end
    bool closed = false;      // single-edge closed loop (circle / self-closing spline)
    // Exact full-circle params (when type=="circle"). Nesting uses these for area /
    // containment so a circle-in-circle washer is classified without depending on the
    // N-gon sample ring (which can put both centroids at the shared centre and leave
    // ray-cast containment ambiguous at vertices). Geometry stays a true gp_Circ edge.
    bool is_circle = false;
    Eigen::Vector2d circle_center{0, 0};
    double circle_radius = 0.0;
    // 2D sample points to splice into the loop polygon AFTER p_start when this edge
    // is traversed start->end. Empty for straight/analytic edges (line/arc) so their
    // loop polygons stay byte-identical to the pre-spline behavior; populated for
    // circles (nesting fallback + shoelace orientation) and curved through-point
    // edges (splines) so the shoelace area / containment tests see the real curve
    // shape instead of just the two endpoints. For an OPEN spline these are the
    // strictly-interior points (the end vertex is supplied by the next edge's
    // start); for a self-closing spline (closed==true) these are every unique ring
    // point after the start (the start closes the ring via the shoelace wrap).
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
            // Sampled ring still fills the loop polygon for shoelace orientation and as
            // a fallback when mixing circles with non-circle loops — same N=64 as
            // session.cpp::reg_build_edge. Geometry remains a true gp_Circ edge.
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
            out.closed = false;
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
    return false;  // unsupported entity type (point/style_spline/ellipse/...) — skip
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
            while (a1 <= a0) a1 += 360.0;
            if (r <= kEps || R - r <= kEps) {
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
            // real shape — not just a chord — to the area/containment polygon. Straight and
            // analytic edges have empty interior, so line/arc loops stay byte-identical.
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

// Do two top-level loops share material — do their filled footprints overlap, touch,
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
void nest_loops(const std::vector<Loop>& loops, std::vector<double>& area,
                std::vector<int>& parent, std::vector<int>& depth) {
    const size_t n = loops.size();
    area.assign(n, 0.0);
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
    std::vector<TopoDS_Face> faces;
    if (!solved_entities.is_object()) return faces;

    // 1) Build one lifted OCCT edge per non-construction line/circle/arc.
    std::vector<SketchEdge> edges;
    std::set<std::string> ignored;
    for (auto it = solved_entities.begin(); it != solved_entities.end(); ++it) {
        append_entity_edges(it.value(), plane, edges, &ignored);
    }
    if (edges.empty()) throw_if_ignored(ignored);
    if (edges.empty()) return faces;

    // 2) Detect closed loops (circles + chained open edges).
    std::vector<Loop> loops = detect_loops(edges);
    if (loops.empty()) return faces;

    // 3) even-odd nesting: for each loop, its parent is the smallest-area loop
    //    that contains it. Full circles use exact centre/radius so a concentric
    //    pair nests as outer+hole (annulus); poly loops use centroid + point-in-poly.
    //    Loops with no parent are outer regions; a loop whose parent is an outer
    //    region is that region's hole. (One nesting level — outer + direct holes.)
    const size_t n = loops.size();
    std::vector<double> area;
    std::vector<int> parent, depth;
    nest_loops(loops, area, parent, depth);

    // 4) Build one face per OUTER region (even depth — a top-level material loop)
    //    with its DIRECT child loops added as reversed (hole) wires. We normalise
    //    every loop to CCW first (positive signed area), then reverse each hole so
    //    OCCT subtracts it — mirroring _region_face / _orient_ccw. Without the CCW
    //    normalisation a clockwise outer loop made the hole reversal a no-op (the
    //    "square+circle extrudes solid disc instead of a washer" bug).
    auto wire_ccw = [&](const Loop& lp) -> TopoDS_Wire {
        TopoDS_Wire w = make_wire(lp.edges);
        if (w.IsNull()) return w;
        if (signed_area(lp.poly) < 0.0) w = TopoDS::Wire(w.Reversed());
        return w;
    };
    for (size_t i = 0; i < n; ++i) {
        if (depth[i] != 0) continue;  // only top-level loops start a region

        TopoDS_Wire outer = wire_ccw(loops[i]);
        if (outer.IsNull()) continue;

        BRepBuilderAPI_MakeFace mf(outer, /*OnlyPlane=*/true);
        // Direct children (parent == i, depth 1) become holes.
        for (size_t j = 0; j < n; ++j) {
            if (parent[j] != (int)i || depth[j] != 1) continue;
            TopoDS_Wire hole = wire_ccw(loops[j]);
            if (hole.IsNull()) continue;
            mf.Add(TopoDS::Wire(hole.Reversed()));  // reverse CCW -> CW so it cuts
        }
        if (!mf.IsDone()) continue;
        faces.push_back(mf.Face());
    }

    return faces;
}

std::vector<TopoDS_Face> all_region_faces_from_solved_sketch(
    const nlohmann::json& solved_entities, const SketchPlane& plane) {
    // Same pipeline as faces_from_solved_sketch but emit a face per loop (material +
    // void). Duplicates the nesting walk rather than threading a flag through the
    // public material-only entry so that entry stays byte-identical for callers.
    std::vector<TopoDS_Face> faces;
    if (!solved_entities.is_object()) return faces;

    std::vector<SketchEdge> edges;
    std::set<std::string> ignored;
    for (auto it = solved_entities.begin(); it != solved_entities.end(); ++it) {
        append_entity_edges(it.value(), plane, edges, &ignored);
    }
    if (edges.empty()) return faces;

    std::vector<Loop> loops = detect_loops(edges);
    if (loops.empty()) return faces;

    const size_t n = loops.size();
    std::vector<double> area;
    std::vector<int> parent, depth;
    nest_loops(loops, area, parent, depth);

    auto wire_ccw = [&](const Loop& lp) -> TopoDS_Wire {
        TopoDS_Wire w = make_wire(lp.edges);
        if (w.IsNull()) return w;
        if (signed_area(lp.poly) < 0.0) w = TopoDS::Wire(w.Reversed());
        return w;
    };

    // Every loop is a region face (material or void); direct children are its holes.
    // This mirrors session.cpp::reg_region_face used by doc_sketch_regions.
    for (size_t i = 0; i < n; ++i) {
        TopoDS_Wire outer = wire_ccw(loops[i]);
        if (outer.IsNull()) continue;
        BRepBuilderAPI_MakeFace mf(outer, /*OnlyPlane=*/true);
        for (size_t j = 0; j < n; ++j) {
            if (parent[j] != (int)i) continue;
            TopoDS_Wire hole = wire_ccw(loops[j]);
            if (hole.IsNull()) continue;
            mf.Add(TopoDS::Wire(hole.Reversed()));
        }
        if (!mf.IsDone()) continue;
        faces.push_back(mf.Face());
    }
    return faces;
}

std::vector<std::vector<TopoDS_Face>> connected_material_regions(
    const nlohmann::json& solved_entities, const SketchPlane& plane) {
    // Same pipeline as faces_from_solved_sketch (this file's convention: duplicate the
    // nesting walk rather than thread a flag through the public entry so that entry
    // stays byte-identical for callers), then union-find the depth-0 loops by 2D
    // footprint connectivity.
    std::vector<std::vector<TopoDS_Face>> groups;
    if (!solved_entities.is_object()) return groups;

    std::vector<SketchEdge> edges;
    std::set<std::string> ignored;
    for (auto it = solved_entities.begin(); it != solved_entities.end(); ++it) {
        append_entity_edges(it.value(), plane, edges, &ignored);
    }
    if (edges.empty()) return groups;

    std::vector<Loop> loops = detect_loops(edges);
    if (loops.empty()) return groups;

    const size_t n = loops.size();
    std::vector<double> area;
    std::vector<int> parent, depth;
    nest_loops(loops, area, parent, depth);

    // Top-level (material) loops, in loop order — the same loops whose faces
    // faces_from_solved_sketch emits.
    std::vector<size_t> outers;
    for (size_t i = 0; i < n; ++i)
        if (depth[i] == 0) outers.push_back(i);
    if (outers.empty()) return groups;

    // Union-find over the top-level loops; representative = lowest member slot, so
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
            if (loops_share_material(loops[outers[k]], loops[outers[m]])) {
                const size_t rk = find(k), rm = find(m);
                uf[std::max(rk, rm)] = std::min(rk, rm);
            }
        }

    auto wire_ccw = [&](const Loop& lp) -> TopoDS_Wire {
        TopoDS_Wire w = make_wire(lp.edges);
        if (w.IsNull()) return w;
        if (signed_area(lp.poly) < 0.0) w = TopoDS::Wire(w.Reversed());
        return w;
    };

    // One group per representative, in ascending representative order.
    std::vector<size_t> reps;
    for (size_t k = 0; k < outers.size(); ++k)
        if (find(k) == k) reps.push_back(k);
    std::sort(reps.begin(), reps.end());
    for (size_t rep : reps) {
        std::vector<TopoDS_Face> faces;
        for (size_t k = 0; k < outers.size(); ++k) {
            if (find(k) != rep) continue;
            const size_t i = outers[k];
            TopoDS_Wire outer = wire_ccw(loops[i]);
            if (outer.IsNull()) continue;
            BRepBuilderAPI_MakeFace mf(outer, /*OnlyPlane=*/true);
            for (size_t j = 0; j < n; ++j) {
                if (parent[j] != (int)i || depth[j] != 1) continue;
                TopoDS_Wire hole = wire_ccw(loops[j]);
                if (hole.IsNull()) continue;
                mf.Add(TopoDS::Wire(hole.Reversed()));
            }
            if (!mf.IsDone()) continue;
            faces.push_back(mf.Face());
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
