// core/cam/extract.cpp — OCCT implementation of the CAM geometry extraction
// adapter (declared OCCT-free in cam/extract.h). Lives in the chudware_doc lib, which
// links the OCCT data-exchange + topology toolkits. Bridges a live B-rep part to
// the OCCT-free CAM operation generators.
#include "cam/extract.h"

#include <algorithm>
#include <bitset>
#include <cmath>
#include <map>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Section.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepIntCurveSurface_Inter.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <GeomAPI_ProjectPointOnSurf.hxx>
#include <GeomAdaptor_Curve.hxx>
#include <Geom_Line.hxx>
#include <BRep_Tool.hxx>
#include <TopoDS_Wire.hxx>
#include <Bnd_Box.hxx>
#include <GCPnts_QuasiUniformDeflection.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <GCPnts_UniformDeflection.hxx>
#include <string>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Ax1.hxx>
#include <gp_Ax2.hxx>
#include <gp_Ax3.hxx>
#include <gp_Circ.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Lin.hxx>
#include <gp_Pln.hxx>

#include "cam/turn/plan.h"
#include "doc/formats.h"
#include "doc/session_internal.h"
#include "geom/booleans.h"

namespace chudware {
namespace cam {

using nlohmann::json;

namespace {

// merge all imported bodies into one bbox + a representative compound
struct Loaded {
    std::vector<TopoDS_Shape> shapes;
    json bounds;  // an open document's exact box
    bool ok = false;
    std::string error;
};
// The solids of an open document, as private copies without the display's mesh: a shape with a
// mesh is measured by it.
Loaded load_document(const std::string& doc_id) {
    Loaded L;
    try {
        L.bounds = doc::doc_bbox(doc_id);
        doc::session_detail::DocLock lk;
        for (const TopoDS_Shape& body :
             doc::session_detail::gather_export_shapes(doc::session_detail::require_session(doc_id))) {
            if (body.IsNull()) continue;
            const TopoDS_Shape copy = BRepBuilderAPI_Copy(body, /*copyGeom=*/Standard_False,
                                                          /*copyMesh=*/Standard_False).Shape();
            const std::size_t before = L.shapes.size();
            for (TopExp_Explorer ex(copy, TopAbs_SOLID); ex.More(); ex.Next())
                L.shapes.push_back(ex.Current());
            if (L.shapes.size() == before) L.shapes.push_back(copy);  // a surface body
        }
        L.ok = !L.shapes.empty();
        if (!L.ok) L.error = "cam_extract: the document has no solid bodies";
    } catch (const std::exception& e) {
        L.error = std::string("cam_extract: ") + e.what();
    } catch (const Standard_Failure& e) {
        L.error = std::string("cam_extract: ") + e.GetMessageString();
    }
    return L;
}

Loaded load(const json& params) {
    Loaded L;
    std::string path = params.value("path", std::string());
    if (path.empty() && params.contains("doc_id"))
        return load_document(params["doc_id"].get<std::string>());
    if (path.empty()) { L.error = "cam_extract: 'path' or 'doc_id' is required"; return L; }
    try {
        std::string fmt = doc::detect_format(path);
        auto bodies = doc::import_bodies(path, fmt);
        for (auto& b : bodies) if (!b.second.IsNull()) L.shapes.push_back(b.second);
        L.ok = !L.shapes.empty();
        if (!L.ok) L.error = "cam_extract: no solids in " + path;
    } catch (const std::exception& e) {
        L.error = std::string("cam_extract import failed: ") + e.what();
    }
    return L;
}

void bbox_of(const std::vector<TopoDS_Shape>& shapes, double& xmin, double& ymin, double& zmin,
             double& xmax, double& ymax, double& zmax) {
    Bnd_Box box;
    for (auto& s : shapes) BRepBndLib::Add(s, box);
    box.Get(xmin, ymin, zmin, xmax, ymax, zmax);
}

// Discretize an edge to a polyline that always spans the whole edge. Uniform deflection
// can give up on approximated section curves at a fine deflection; an edge dropped here
// broke the outline chain and truncated the section, so fall back to quasi-uniform, then
// tangential deflection, then plain parameter sampling, and pin the exact end points.
std::vector<std::array<double, 3>> edge_points(const TopoDS_Edge& e, double defl) {
    std::vector<std::array<double, 3>> pts;
    BRepAdaptor_Curve c(e);
    const double f = c.FirstParameter(), l = c.LastParameter();
    defl = std::max(defl, 1e-4);
    // GCPnts_TangentialDeflection has no IsDone(): it throws on failure instead.
    auto take = [&](auto& d, bool done) {
        if (!done || d.NbPoints() < 2) return false;
        for (int i = 1; i <= d.NbPoints(); ++i) {
            const gp_Pnt p = d.Value(i);
            pts.push_back({p.X(), p.Y(), p.Z()});
        }
        return true;
    };
    bool ok = false;
    try {
        GCPnts_UniformDeflection d(c, defl, f, l);
        ok = take(d, d.IsDone());
    } catch (const Standard_Failure&) {}
    if (!ok) {
        pts.clear();
        try {
            GCPnts_QuasiUniformDeflection d(c, defl, f, l);
            ok = take(d, d.IsDone());
        } catch (const Standard_Failure&) {}
    }
    if (!ok) {
        pts.clear();
        try {
            GCPnts_TangentialDeflection d(c, f, l, 0.05, defl);
            ok = take(d, true);
        } catch (const Standard_Failure&) {}
    }
    if (!ok) {
        pts.clear();
        const int n = 256;
        for (int i = 0; i <= n; ++i) {
            const gp_Pnt p = c.Value(f + (l - f) * i / n);
            pts.push_back({p.X(), p.Y(), p.Z()});
        }
    }
    const gp_Pnt a = c.Value(f), b = c.Value(l);
    pts.front() = {a.X(), a.Y(), a.Z()};
    pts.back() = {b.X(), b.Y(), b.Z()};
    return pts;
}

bool point_in_loop(double px, double py, const json& o) {
    bool in = false;
    size_t n = o.size();
    for (size_t i = 0, j = n - 1; i < n; j = i++) {
        double xi = o[i][0], yi = o[i][1], xj = o[j][0], yj = o[j][1];
        if (((yi > py) != (yj > py)) && (px < (xj - xi) * (py - yi) / (yj - yi) + xi)) in = !in;
    }
    return in;
}

// chain section edges (at constant Z) into closed XY loops, each {outer, holes:[]}.
// A chain that does not close is never returned as a loop: it is counted in *open_chains
// so the caller can say the section is incomplete instead of handing back a cut-off outline.
json section_loops(const std::vector<TopoDS_Shape>& shapes, double z, double defl,
                   int* open_chains = nullptr) {
    json loops = json::array();
    gp_Pln plane(gp_Pnt(0, 0, z), gp_Dir(0, 0, 1));
    std::vector<std::vector<std::array<double, 2>>> segs;
    for (auto& s : shapes) {
        BRepAlgoAPI_Section sec(s, plane, Standard_False);
        sec.ComputePCurveOn1(Standard_False);
        sec.Approximation(Standard_True);
        sec.Build();
        if (!sec.IsDone()) continue;
        TopExp_Explorer ex(sec.Shape(), TopAbs_EDGE);
        for (; ex.More(); ex.Next()) {
            auto pts = edge_points(TopoDS::Edge(ex.Current()), defl);
            if (pts.size() < 2) continue;
            std::vector<std::array<double, 2>> poly;
            for (auto& p : pts) poly.push_back({p[0], p[1]});
            segs.push_back(std::move(poly));
        }
    }
    // Chain segments end-to-end (at either end of the growing chain) into closed loops.
    // Section edges share exact vertices; the tolerance only absorbs approximation noise.
    const double tol = std::max(1e-3, 0.5 * defl);
    auto dist = [](const std::array<double, 2>& a, const std::array<double, 2>& b) {
        return std::hypot(a[0] - b[0], a[1] - b[1]);
    };
    std::vector<bool> used(segs.size(), false);
    int open = 0;
    for (size_t i = 0; i < segs.size(); ++i) {
        if (used[i] || segs[i].size() < 2) continue;
        used[i] = true;
        std::vector<std::array<double, 2>> chain = segs[i];
        bool extended = true;
        while (extended && dist(chain.front(), chain.back()) >= tol) {
            extended = false;
            for (size_t j = 0; j < segs.size(); ++j) {
                if (used[j]) continue;
                const auto& sg = segs[j];
                if (dist(chain.back(), sg.front()) < tol) {
                    chain.insert(chain.end(), sg.begin() + 1, sg.end());
                } else if (dist(chain.back(), sg.back()) < tol) {
                    chain.insert(chain.end(), sg.rbegin() + 1, sg.rend());
                } else if (dist(chain.front(), sg.back()) < tol) {
                    chain.insert(chain.begin(), sg.begin(), sg.end() - 1);
                } else if (dist(chain.front(), sg.front()) < tol) {
                    chain.insert(chain.begin(), sg.rbegin(), sg.rend() - 1);
                } else {
                    continue;
                }
                used[j] = true;
                extended = true;
                if (dist(chain.front(), chain.back()) < tol) break;
            }
        }
        if (dist(chain.front(), chain.back()) >= tol) { ++open; continue; }
        chain.pop_back();  // closing point repeats the first
        if (chain.size() < 3) continue;
        json outer = json::array();
        for (auto& p : chain) outer.push_back(json::array({p[0], p[1]}));
        loops.push_back(json{{"outer", outer}, {"holes", json::array()}});
    }
    if (open_chains) *open_chains += open;
    return loops;
}

json section_regions(const std::vector<TopoDS_Shape>& shapes, double z, double defl,
                     int* open_chains = nullptr) {
    json loops = section_loops(shapes, z, defl, open_chains);
    // nest holes: a loop fully inside another is that one's hole (simple area sort)
    auto area = [](const json& loop) {
        const json& o = loop["outer"];
        double a = 0;
        size_t n = o.size();
        for (size_t i = 0; i < n; ++i) {
            double x1 = o[i][0], y1 = o[i][1];
            double x2 = o[(i + 1) % n][0], y2 = o[(i + 1) % n][1];
            a += x1 * y2 - x2 * y1;
        }
        return std::fabs(a) * 0.5;
    };
    // sort by area descending; attach smaller loops contained in a larger one as holes
    std::vector<size_t> order(loops.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return area(loops[a]) > area(loops[b]); });
    json result = json::array();
    std::vector<bool> consumed(loops.size(), false);
    for (size_t oi = 0; oi < order.size(); ++oi) {
        size_t a = order[oi];
        if (consumed[a]) continue;
        json reg = loops[a];
        for (size_t oj = oi + 1; oj < order.size(); ++oj) {
            size_t b = order[oj];
            if (consumed[b]) continue;
            double px = loops[b]["outer"][0][0], py = loops[b]["outer"][0][1];
            if (point_in_loop(px, py, reg["outer"])) { reg["holes"].push_back(loops[b]["outer"]); consumed[b] = true; }
        }
        consumed[a] = true;
        result.push_back(reg);
    }
    return result;
}

// Enclosed pockets that open upward. Each has a flat floor facing +Z with nothing above it; its
// boundary is the void loop around that floor just above it, and material left standing inside
// the loop is an island. A hole through the floor is void too, so it needs no island.
json pockets_json(const std::vector<TopoDS_Shape>& shapes, double zmax, double defl) {
    constexpr double EPS = 0.02;  // mm above the floor, clear of the coplanar face itself
    json pockets = json::array();
    // Cutting the part takes most of the time, and pockets often share a depth.
    struct Section {
        json loops;
        std::vector<int> depth;  // how many others each loop lies in
    };
    std::map<double, Section> sections;
    const auto section_above = [&](double z) -> const Section& {
        const auto [it, fresh] = sections.try_emplace(z);
        Section& cut = it->second;
        if (!fresh) return cut;
        cut.loops = section_loops(shapes, z + EPS, defl);
        const json& loops = cut.loops;
        cut.depth.assign(loops.size(), 0);
        for (size_t a = 0; a < loops.size(); ++a)
            for (size_t b = 0; b < loops.size(); ++b)
                if (a != b && point_in_loop(loops[a]["outer"][0][0], loops[a]["outer"][0][1],
                                            loops[b]["outer"]))
                    ++cut.depth[a];
        return cut;
    };
    std::vector<BRepIntCurveSurface_Inter> above(shapes.size());
    for (size_t i = 0; i < shapes.size(); ++i) above[i].Load(shapes[i], 1e-6);
    for (auto& s : shapes) {
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            const TopoDS_Face f = TopoDS::Face(ex.Current());
            BRepAdaptor_Surface surf(f);
            if (surf.GetType() != GeomAbs_Plane) continue;
            const gp_Pln pln = surf.Plane();
            gp_Dir n = pln.Axis().Direction();
            if (!pln.Position().Direct()) n.Reverse();
            if (f.Orientation() == TopAbs_REVERSED) n.Reverse();
            const double z = pln.Location().Z();
            if (n.Z() < 0.9999 || z > zmax - 2 * EPS) continue;

            double u0, u1, v0, v1;
            BRepTools::UVBounds(f, u0, u1, v0, v1);
            bool found = false;
            gp_Pnt p;
            constexpr int N = 24;
            for (int i = 0; i < N && !found; ++i)
                for (int j = 0; j < N && !found; ++j) {
                    const gp_Pnt2d uv(u0 + (u1 - u0) * (i + 0.5) / N, v0 + (v1 - v0) * (j + 0.5) / N);
                    if (BRepClass_FaceClassifier(f, uv, 1e-6).State() != TopAbs_IN) continue;
                    p = surf.Value(uv.X(), uv.Y());
                    found = true;
                }
            if (!found) continue;

            bool covered = false;
            const GeomAdaptor_Curve up(new Geom_Line(p, gp_Dir(0, 0, 1)));
            for (BRepIntCurveSurface_Inter& hit : above) {
                for (hit.Init(up); hit.More(); hit.Next())
                    if (hit.W() > EPS) { covered = true; break; }
                if (covered) break;
            }
            if (covered) continue;

            const auto& [loops, depth] = section_above(z);
            int wall = -1;  // innermost loop around the floor; odd depth = void inside material
            for (size_t a = 0; a < loops.size(); ++a)
                if (point_in_loop(p.X(), p.Y(), loops[a]["outer"]) &&
                    (wall < 0 || depth[a] > depth[wall]))
                    wall = static_cast<int>(a);
            if (wall < 0 || depth[wall] % 2 == 0) continue;  // an open step, not a pocket

            const json& outer = loops[wall]["outer"];
            bool known = false;  // several floor faces can share one pocket
            for (auto& k : pockets)
                if (std::fabs(k["z"].get<double>() - z) < 1e-4 &&
                    point_in_loop(p.X(), p.Y(), k["outer"])) { known = true; break; }
            if (known) continue;
            json islands = json::array();
            for (size_t a = 0; a < loops.size(); ++a)
                if (depth[a] == depth[wall] + 1 &&
                    point_in_loop(loops[a]["outer"][0][0], loops[a]["outer"][0][1], outer))
                    islands.push_back(loops[a]["outer"]);
            pockets.push_back(json{{"outer", outer}, {"holes", islands}, {"z", z}});
        }
    }
    // Shallowest first: the stock over a low island goes before the pocket around it.
    std::sort(pockets.begin(), pockets.end(),
              [](const json& a, const json& b) { return a["z"].get<double>() > b["z"].get<double>(); });
    return pockets;
}

json mesh_json(const std::vector<TopoDS_Shape>& shapes, double defl) {
    json verts = json::array(), tris = json::array();
    int base = 0;
    for (auto& s : shapes) {
        doc::TessOptions to;
        to.lin_deflection = defl;
        doc::MeshData md = doc::shape_to_mesh(s, to);
        for (double v : md.verts) verts.push_back(v);
        for (uint32_t i : md.tris) tris.push_back((int)i + base);
        base += (int)md.vertex_count();
    }
    return json{{"verts", verts}, {"tris", tris}};
}

// The faces of the bodies with their boxes, and the edges of the level ones, for bore_is_open.
struct NearFaces {
    struct Edge {
        Bnd_Box box;
        bool ring = false;  // a whole level circle, about (x, y)
        bool within = false;  // the face lies inside the ring
        double x = 0, y = 0, r = 0;
    };
    struct Face {
        BRepAdaptor_Surface surface;
        Bnd_Box box;
        bool inward = false;  // of a cylinder or cone: it faces its axis
        bool level = false;
        std::vector<Edge> edges;  // of a level face
    };
    std::vector<Face> faces;

    explicit NearFaces(const std::vector<TopoDS_Shape>& shapes) {
        for (const auto& shape : shapes)
            for (TopExp_Explorer ex(shape, TopAbs_FACE); ex.More(); ex.Next()) {
                const TopoDS_Face face = TopoDS::Face(ex.Current());
                Face f;
                f.surface.Initialize(face);
                BRepBndLib::Add(face, f.box, false);
                const auto type = f.surface.GetType();
                if (type == GeomAbs_Cylinder)
                    f.inward = (face.Orientation() == TopAbs_REVERSED) ==
                               f.surface.Cylinder().Position().Direct();
                f.level = type == GeomAbs_Plane &&
                          std::fabs(f.surface.Plane().Axis().Direction().Z()) > 1 - 1e-12;
                for (TopExp_Explorer ee(face, TopAbs_EDGE); f.level && ee.More(); ee.Next()) {
                    const TopoDS_Edge edge = TopoDS::Edge(ee.Current());
                    Edge e;
                    BRepBndLib::Add(edge, e.box, false);
                    const BRepAdaptor_Curve curve(edge);
                    if (curve.GetType() == GeomAbs_Circle &&
                        curve.LastParameter() - curve.FirstParameter() > 2 * M_PI - 1e-9) {
                        const gp_Circ circle = curve.Circle();
                        // Along an edge of a face, the face lies on the left seen against its normal.
                        const gp_Ax3 at = f.surface.Plane().Position();
                        const bool up = (at.XDirection().Crossed(at.YDirection()).Z() > 0) ==
                                        (face.Orientation() == TopAbs_FORWARD);
                        const bool left = (circle.Axis().Direction().Z() > 0) ==
                                          (edge.Orientation() == TopAbs_FORWARD);
                        e.ring = true;
                        e.within = left == up;
                        e.x = circle.Location().X();
                        e.y = circle.Location().Y();
                        e.r = circle.Radius();
                    }
                    f.edges.push_back(e);
                }
                faces.push_back(std::move(f));
            }
    }
};

// Whether the faces near an upright bore prove that no material is in it: none of them enters it,
// and the wall of a hole of that very size stands around it. False when they leave any doubt.
bool bore_is_open(const NearFaces& near_faces, double x, double y, double z0, double z1,
                  double radius) {
    constexpr double eps = 1e-7;
    Bnd_Box bore;
    bore.Update(x - radius, y - radius, z0, x + radius, y + radius, z1);
    const auto upright = [&](const gp_Ax1& axis) {
        return std::fabs(axis.Direction().Z()) > 1 - 1e-12 &&
               std::hypot(axis.Location().X() - x, axis.Location().Y() - y) < eps;
    };
    bool walled = false;
    for (const NearFaces::Face& face : near_faces.faces) {
        if (face.box.IsOut(bore)) continue;
        double x0, y0, low, x1, y1, high;
        face.box.Get(x0, y0, low, x1, y1, high);
        low = std::max(low, z0);
        high = std::min(high, z1);
        const auto type = face.surface.GetType();
        if (type == GeomAbs_Cylinder) {
            const gp_Cylinder cylinder = face.surface.Cylinder();
            if (!upright(cylinder.Axis()) || cylinder.Radius() < radius) return false;
            walled = walled || (face.inward && cylinder.Radius() < radius + 1e-4 && high - low > 1e-6);
        } else if (type == GeomAbs_Cone) {
            const gp_Cone cone = face.surface.Cone();
            if (!upright(cone.Axis())) return false;
            const double slope = std::tan(cone.SemiAngle()) * (cone.Axis().Direction().Z() > 0 ? 1 : -1);
            const auto at = [&](double z) {
                return cone.RefRadius() + (z - cone.Location().Z()) * slope;
            };
            if (std::min(at(low), at(high)) < radius) return false;
        } else if (face.level) {
            // The nearest ring about the axis, with the face around it and no other edge inside.
            const NearFaces::Edge* ring = nullptr;
            for (const auto& edge : face.edges)
                if (edge.ring && std::hypot(edge.x - x, edge.y - y) < eps && edge.r >= radius &&
                    (!ring || edge.r < ring->r))
                    ring = &edge;
            if (!ring || ring->within) return false;
            Bnd_Box inside;
            inside.Update(x - ring->r, y - ring->r, low - 1, x + ring->r, y + ring->r, high + 1);
            for (const auto& edge : face.edges)
                if (&edge != ring && !edge.box.IsOut(inside)) return false;
        } else {
            return false;
        }
    }
    return walled;
}

// The drill approaches from +Z. A centre ray misses a lip over just part
// of the opening. Test the swept bore against every body, leaving a small
// clearance at the nominal wall and floor to avoid coincident B-reps.
bool clear_from_top(const std::vector<TopoDS_Shape>& shapes, const NearFaces& near_faces, double zmax,
                    double x, double y, double bottom, double radius) {
    constexpr double eps = 1e-5;
    if (radius <= eps || zmax <= bottom + eps) return false;
    if (bore_is_open(near_faces, x, y, bottom + eps, zmax + eps, radius - eps)) return true;
    try {
        const gp_Ax2 axis(gp_Pnt(x, y, bottom + eps), gp_Dir(0, 0, 1));
        const auto bore = BRepPrimAPI_MakeCylinder(axis, radius - eps, zmax - bottom).Shape();
        for (const auto& shape : shapes) {
            const TopoDS_Shape common = ::geom::common(shape, bore);  // leaves the open part as it is
            if (common.IsNull() || TopExp_Explorer(common, TopAbs_FACE).More()) return false;
        }
    } catch (const Standard_Failure&) {
        return false;
    }
    return true;
}

// Hole extraction for auto-drill: recognizes plain holes, counterbores
// (coaxial cylinders of different diameter), countersinks (cone faces), and tilted holes.
// Tilt allowance is 0.95 (was 0.99 = Z-only); the tilt angle is emitted so the caller can
// decide whether a 3-axis machine can program it.
json holes_json(const std::vector<TopoDS_Shape>& shapes, double zmax) {
    constexpr double PI = 3.14159265358979323846;
    constexpr double AXIS_TOL = 0.95;  // |axis.Z()| >= this counts as a drillable (near-Z) hole
    constexpr double XY_TOL = 1e-2;     // coaxial-grouping tolerance for axis XY

    // `around` marks the directions (5 deg bins) from the axis in which the wall exists.
    struct Cyl { double x, y, ztop, zbot, r, tilt; std::bitset<72> around; };
    // Opposing blind holes can share an axis and a diameter but leave a web.
    auto connected = [&](const Cyl& a, const Cyl& b) {
        return std::hypot(a.x - b.x, a.y - b.y) < XY_TOL &&
               std::max(a.zbot, b.zbot) <= std::min(a.ztop, b.ztop) + 1e-6;
    };
    struct Cone { double x, y, angle_deg, outer_dia; };
    std::vector<Cyl> cyls;
    std::vector<Cone> cones;

    for (auto& s : shapes) {
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            TopoDS_Face f = TopoDS::Face(ex.Current());
            BRepAdaptor_Surface surf(f);
            GeomAbs_SurfaceType st = surf.GetType();
            if (st != GeomAbs_Cylinder && st != GeomAbs_Cone) continue;
            Bnd_Box fb;
            BRepBndLib::AddOptimal(f, fb, false, false);
            double x0, y0, z0, x1, y1, z1;
            fb.Get(x0, y0, z0, x1, y1, z1);

            if (st == GeomAbs_Cylinder) {
                gp_Cylinder cyl = surf.Cylinder();
                gp_Dir ax = cyl.Axis().Direction();
                double az = std::fabs(ax.Z());
                if (az < AXIS_TOL) continue;
                // A hole's wall faces its own axis. A boss or an outside corner faces away.
                if ((f.Orientation() == TopAbs_REVERSED) != cyl.Position().Direct()) continue;
                gp_Pnt loc = cyl.Axis().Location();
                double tilt = std::acos(std::min(1.0, az)) * 180.0 / PI;
                Cyl h{loc.X(), loc.Y(), z1, z0, cyl.Radius(), tilt, {}};
                double u0, u1, v0, v1;
                BRepTools::UVBounds(f, u0, u1, v0, v1);
                const gp_Dir xd = cyl.Position().XDirection(), yd = cyl.Position().YDirection();
                const int steps = std::max(1, static_cast<int>(std::ceil((u1 - u0) / (PI / 72))));
                for (int i = 0; i < steps; ++i) {
                    const double u = u0 + (u1 - u0) * (i + 0.5) / steps;
                    const double dx = std::cos(u) * xd.X() + std::sin(u) * yd.X();
                    const double dy = std::cos(u) * xd.Y() + std::sin(u) * yd.Y();
                    const double turn = std::atan2(dy, dx) / (2 * PI) + 1.0;
                    h.around.set(static_cast<size_t>(std::floor(turn * 72.0)) % 72);
                }
                // merge coaxial faces of the SAME radius (a cylinder split into seam faces)
                bool dup = false;
                for (auto& e : cyls)
                    if (connected(e, h) && std::fabs(e.r - h.r) < 1e-3) {
                        e.ztop = std::max(e.ztop, h.ztop); e.zbot = std::min(e.zbot, h.zbot);
                        e.around |= h.around; dup = true; break;
                    }
                if (!dup) cyls.push_back(h);
            } else {  // GeomAbs_Cone -> countersink candidate
                gp_Cone cn = surf.Cone();
                gp_Dir ax = cn.Axis().Direction();
                if (std::fabs(ax.Z()) < AXIS_TOL) continue;  // only ~Z-axis countersinks are drillable
                gp_Pnt loc = cn.Axis().Location();
                double angle_deg = 2.0 * std::fabs(cn.SemiAngle()) * 180.0 / PI;  // included (tip) angle
                double outer_dia = std::max(x1 - x0, y1 - y0);  // widest ring of the cone face
                cones.push_back(Cone{loc.X(), loc.Y(), angle_deg, outer_dia});
            }
        }
    }

    // A rounded pocket corner or a slot end wraps at most half way round; a hole wraps further.
    cyls.erase(std::remove_if(cyls.begin(), cyls.end(),
                              [](const Cyl& c) { return c.around.count() <= 38; }), cyls.end());

    // Adjacent coaxial cylinders can form a stepped bore, in any traversal order.
    std::vector<std::vector<int>> groups;
    std::vector<bool> used(cyls.size(), false);
    for (size_t i = 0; i < cyls.size(); ++i) {
        if (used[i]) continue;
        std::vector<int> g{static_cast<int>(i)};
        used[i] = true;
        for (size_t k = 0; k < g.size(); ++k)
            for (size_t j = i + 1; j < cyls.size(); ++j)
                if (!used[j] && connected(cyls[g[k]], cyls[j])) {
                    g.push_back(static_cast<int>(j));
                    used[j] = true;
                }
        groups.push_back(std::move(g));
    }

    const NearFaces near_faces(shapes);
    json points = json::array(), holes = json::array();
    for (auto& g : groups) {
        std::sort(g.begin(), g.end(), [&](int a, int b) { return cyls[a].r < cyls[b].r; });
        const Cyl& minor = cyls[g.front()];  // smallest dia = the drilled through-hole
        const Cyl& major = cyls[g.back()];   // largest dia
        double ztop = -1e30, zbot = 1e30;
        for (int idx : g) { ztop = std::max(ztop, cyls[idx].ztop); zbot = std::min(zbot, cyls[idx].zbot); }
        // Report AXIAL depth (bore length along the tool axis), not the Z-projection: for a
        // tilted hole the drilled depth a driller needs is z_extent / cos(tilt). |axis.Z()| =
        // cos(tilt); guarded so a (near-)horizontal axis can't divide by ~0. Vertical holes
        // (tilt≈0, cos≈1) are unchanged, so counterbore depth_major/minor stay as before.
        const double axz = std::max(1e-3, std::cos(minor.tilt * PI / 180.0));

        json rec{{"x", minor.x}, {"y", minor.y}, {"z", ztop}, {"dia", minor.r * 2},
                 {"depth", (ztop - zbot) / axz}, {"tilt_deg", minor.tilt}};
        std::string kind = "simple";
        if (g.size() >= 2 && std::fabs(major.r - minor.r) > 1e-3) {
            kind = "counterbore";
            rec["dia_major"] = major.r * 2;
            rec["dia_minor"] = minor.r * 2;
            rec["depth_major"] = (major.ztop - major.zbot) / axz;
            rec["depth_minor"] = (minor.ztop - minor.zbot) / axz;
        }
        // Attach a coaxial cone -> countersink on this hole.
        for (auto& cn : cones)
            if (std::hypot(cn.x - minor.x, cn.y - minor.y) < XY_TOL) {
                rec["csink_angle_deg"] = cn.angle_deg;
                rec["csink_outer_dia"] = cn.outer_dia;
                kind = (kind == "counterbore") ? "counterbore_countersink" : "countersink";
                break;
            }
        rec["kind"] = kind;
        const bool accessible = minor.tilt < 1e-5 &&
            clear_from_top(shapes, near_faces, zmax, minor.x, minor.y, zbot, minor.r);
        rec["top_accessible"] = accessible;
        if (accessible) points.push_back(json::array({minor.x, minor.y, ztop}));
        holes.push_back(rec);
    }

    // Standalone countersinks (a cone with no coaxial cylinder) — rare, but record them.
    for (auto& cn : cones) {
        bool matched = false;
        for (auto& g : groups)
            if (std::hypot(cn.x - cyls[g.front()].x, cn.y - cyls[g.front()].y) < XY_TOL) { matched = true; break; }
        if (matched) continue;
        holes.push_back(json{{"x", cn.x}, {"y", cn.y}, {"kind", "countersink"},
                             {"csink_angle_deg", cn.angle_deg}, {"csink_outer_dia", cn.outer_dia}});
    }

    return json{{"points", points}, {"holes", holes}};
}

// Outward normal of a face at surface parameters (u, v); false where it is undefined.
bool outward_normal(const TopoDS_Face& f, const BRepAdaptor_Surface& surf, double u, double v,
                    gp_Pnt& p, gp_Dir& n) {
    gp_Vec du, dv;
    surf.D1(u, v, p, du, dv);
    gp_Vec c = du.Crossed(dv);
    if (c.Magnitude() < 1e-9) return false;
    if (f.Orientation() == TopAbs_REVERSED) c.Reverse();
    n = gp_Dir(c);
    return true;
}

// Side walls a tool's flank can follow. Planes and cones about Z (and any other ruled face
// whose steepest line is straight) have their ruling along the steepest slope, so a rail is
// the face's lower edge plus the end of that line at the top edge. A face where that line
// leaves the surface is not ruled this way and is skipped, never approximated.
json walls_json(const std::vector<TopoDS_Shape>& shapes, double defl) {
    json rails = json::array();
    for (auto& s : shapes) {
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            const TopoDS_Face f = TopoDS::Face(ex.Current());
            BRepAdaptor_Surface surf(f);
            const Handle(Geom_Surface) geom = BRep_Tool::Surface(f);
            Bnd_Box fb;
            BRepBndLib::AddOptimal(f, fb, false, false);
            double x0, y0, z0, x1, y1, z1;
            fb.Get(x0, y0, z0, x1, y1, z1);
            if (z1 - z0 < 0.5) continue;
            // The lower edge: every point within tolerance of the face's lowest Z.
            std::vector<std::array<double, 3>> lower;
            for (TopExp_Explorer ee(f, TopAbs_EDGE); ee.More(); ee.Next()) {
                const TopoDS_Edge e = TopoDS::Edge(ee.Current());
                if (BRep_Tool::Degenerated(e)) continue;
                auto pts = edge_points(e, defl);
                if (std::any_of(pts.begin(), pts.end(),
                                [&](const auto& p) { return p[2] > z0 + 1e-3; })) continue;
                if (pts.size() > lower.size() || lower.empty()) lower = pts;
            }
            if (lower.size() < 2) continue;
            auto closest = [&](const gp_Pnt& p, gp_Pnt& foot, gp_Dir& n) {
                GeomAPI_ProjectPointOnSurf proj(p, geom);
                if (proj.NbPoints() < 1) return -1.0;
                double u, v;
                proj.LowerDistanceParameters(u, v);
                if (!outward_normal(f, surf, u, v, foot, n)) return -1.0;
                return proj.LowerDistance();
            };
            json bottom = json::array(), top = json::array();
            bool ok = true, leaning = false;
            gp_Dir first_n(0, 0, 1);
            for (size_t i = 0; ok && i < lower.size(); ++i) {
                const gp_Pnt p(lower[i][0], lower[i][1], lower[i][2]);
                gp_Pnt foot; gp_Dir n;
                if (closest(p, foot, n) < 0 || std::fabs(n.Z()) > 0.9) { ok = false; break; }
                if (i == 0) first_n = n;
                // steepest line in the tangent plane: Z less its part along the normal
                gp_Vec up = gp_Vec(0, 0, 1) - gp_Vec(n) * n.Z();
                up.Multiply((z1 - p.Z()) / up.Z());
                const gp_Pnt q = p.Translated(up);
                for (double t : {0.5, 1.0}) {
                    gp_Dir m;
                    const double d = closest(p.Translated(up * t), foot, m);
                    if (d < 0 || d > 0.01) ok = false;
                }
                leaning = leaning || std::fabs(n.Z()) > 1e-3;
                bottom.push_back(json::array({p.X(), p.Y(), p.Z()}));
                top.push_back(json::array({q.X(), q.Y(), q.Z()}));
            }
            if (!ok || !leaning) continue;
            // Travel with the solid on the right: the outward normal is on the left.
            const double tx = lower[1][0] - lower[0][0], ty = lower[1][1] - lower[0][1];
            if (-ty * first_n.X() + tx * first_n.Y() < 0) {
                std::reverse(bottom.begin(), bottom.end());
                std::reverse(top.begin(), top.end());
            }
            rails.push_back(json{{"bottom", bottom}, {"top", top}});
        }
    }
    return rails;
}

// Outlines cut into the largest cylinder about the X axis: the inner wires of its faces,
// unrolled the way rotary_wrap reads them (x, arc length from +Z toward +Y).
json wrap_json(const std::vector<TopoDS_Shape>& shapes, double defl) {
    auto coaxial = [](const BRepAdaptor_Surface& surf) {
        if (surf.GetType() != GeomAbs_Cylinder) return false;
        const gp_Ax1 ax = surf.Cylinder().Axis();
        return std::fabs(ax.Direction().X()) > 0.99999 &&
               std::hypot(ax.Location().Y(), ax.Location().Z()) < 1e-2;
    };
    double radius = 0, below = 0;
    for (auto& s : shapes)
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            BRepAdaptor_Surface surf(TopoDS::Face(ex.Current()));
            if (coaxial(surf)) radius = std::max(radius, surf.Cylinder().Radius());
        }
    json contours = json::array();
    if (radius <= 0) return json{{"radius", 0.0}, {"contours", contours}, {"depth", 0.0}};
    for (auto& s : shapes)
        for (TopExp_Explorer ex(s, TopAbs_FACE); ex.More(); ex.Next()) {
            const TopoDS_Face f = TopoDS::Face(ex.Current());
            BRepAdaptor_Surface surf(f);
            if (!coaxial(surf)) continue;
            const double r = surf.Cylinder().Radius();
            if (r < radius - 1e-3) {
                // a pocket floor faces outward; a bore's wall faces the axis
                gp_Pnt p; gp_Dir n;
                double u0, u1, v0, v1;
                BRepTools::UVBounds(f, u0, u1, v0, v1);
                if (outward_normal(f, surf, 0.5 * (u0 + u1), 0.5 * (v0 + v1), p, n) &&
                    n.Y() * p.Y() + n.Z() * p.Z() > 0)
                    below = std::max(below, r);
                continue;
            }
            const TopoDS_Wire outer = BRepTools::OuterWire(f);
            for (TopExp_Explorer we(f, TopAbs_WIRE); we.More(); we.Next()) {
                const TopoDS_Wire w = TopoDS::Wire(we.Current());
                if (w.IsSame(outer)) continue;
                json loop = json::array();
                double last = 0;
                bool first = true;
                for (BRepTools_WireExplorer e(w, f); e.More(); e.Next()) {
                    auto pts = edge_points(e.Current(), defl);
                    if (e.Orientation() == TopAbs_REVERSED) std::reverse(pts.begin(), pts.end());
                    for (size_t i = first ? 0 : 1; i < pts.size(); ++i) {
                        double a = std::atan2(pts[i][1], pts[i][2]);
                        if (!first) while (a - last > M_PI) a -= 2 * M_PI;
                        if (!first) while (a - last < -M_PI) a += 2 * M_PI;
                        last = a;
                        first = false;
                        loop.push_back(json::array({pts[i][0], a * radius}));
                    }
                }
                if (loop.size() > 3) loop.erase(loop.size() - 1);   // the closing point repeats
                if (loop.size() >= 3) contours.push_back(loop);
            }
        }
    return json{{"radius", radius}, {"contours", contours},
                {"depth", below > 0 ? radius - below : 1.0}};
}

// +X turning silhouette from a Y=0 section (radius vs axial Z)
// The part's XZ section (x >= 0 half), chained into its outside profile from the free end
// to the chuck-side corner, plus the bore when there is one. Points are [z, radius].
json profile_json(const std::vector<TopoDS_Shape>& shapes, double defl, json* bore) {
    gp_Pln plane(gp_Pnt(0, 0, 0), gp_Dir(0, 1, 0));  // plane normal +Y -> the XZ plane
    std::vector<std::vector<std::array<double, 2>>> edges;  // (x, z) polylines
    for (auto& s : shapes) {
        BRepAlgoAPI_Section sec(s, plane, Standard_False);
        sec.Approximation(Standard_True);
        sec.Build();
        if (!sec.IsDone()) continue;
        TopExp_Explorer ex(sec.Shape(), TopAbs_EDGE);
        for (; ex.More(); ex.Next()) {
            std::vector<std::array<double, 2>> poly;
            for (auto& p : edge_points(TopoDS::Edge(ex.Current()), defl)) poly.push_back({p[0], p[2]});
            if (poly.size() > 1) edges.push_back(std::move(poly));
        }
    }
    const turn::TurnedProfiles tp = turn::turned_profiles(edges, std::max(1e-3, defl * 0.1));
    auto to_json = [](const std::vector<turn::ZR>& pts) {
        json a = json::array();
        for (const auto& p : pts) a.push_back(json::array({p.z, p.r}));
        return a;
    };
    *bore = to_json(tp.id);
    return to_json(tp.od);
}

}  // namespace

json cam_extract(const json& params) {
    Loaded L = load(params);
    if (!L.ok) return json{{"error", L.error}};
    std::string kind = params.value("kind", std::string("all"));
    double defl = params.value("deflection", 0.1);
    double xmin, ymin, zmin, xmax, ymax, zmax;
    if (L.bounds.is_null()) {
        bbox_of(L.shapes, xmin, ymin, zmin, xmax, ymax, zmax);
    } else {
        // As much larger as the box of a file's shapes, so that a plane at its end misses the part.
        const double gap = Precision::Confusion();
        const json &lo = L.bounds["min"], &hi = L.bounds["max"];
        xmin = lo[0].get<double>() - gap; ymin = lo[1].get<double>() - gap; zmin = lo[2].get<double>() - gap;
        xmax = hi[0].get<double>() + gap; ymax = hi[1].get<double>() + gap; zmax = hi[2].get<double>() + gap;
    }
    json bbox{{"min", json::array({xmin, ymin, zmin})}, {"max", json::array({xmax, ymax, zmax})}};

    json out;
    out["bbox"] = bbox;
    auto add_stock = [&]() {
        double cx = (xmin + xmax) * 0.5, cy = (ymin + ymax) * 0.5;
        double r = 0.5 * std::max(xmax - xmin, ymax - ymin);
        out["stock"] = json{
            {"box", json{{"min", json::array({xmin, ymin, zmin})}, {"max", json::array({xmax, ymax, zmax})}}},
            {"cylinder", json{{"base", json::array({cx, cy, zmin})}, {"radius", r}, {"height", zmax - zmin}}}};
    };

    try {
        if (kind == "stock") { add_stock(); }
        else if (kind == "mesh") { out["mesh"] = mesh_json(L.shapes, defl); }
        else if (kind == "section") {
            double z = params.value("z", zmax);
            if (params.contains("z_rel")) z = zmin + params["z_rel"].get<double>() * (zmax - zmin);
            int open = 0;
            out["regions"] = section_regions(L.shapes, z, defl, &open);
            if (open > 0)
                return json{{"error", "cam_extract: the section at z=" + std::to_string(z) + " has " +
                                          std::to_string(open) +
                                          " boundary chain(s) that do not close; the outline would be "
                                          "incomplete (is z on a face, or the solid open?)"}};
        } else if (kind == "pockets") {
            out["pockets"] = pockets_json(L.shapes, zmax, defl);
        } else if (kind == "sections") {
            json levels = json::array();
            if (params.contains("z_levels"))
                for (auto& zj : params["z_levels"]) {
                    double z = zj.get<double>();
                    int open = 0;
                    levels.push_back(json{{"z", z}, {"regions", section_regions(L.shapes, z, defl, &open)}});
                    if (open > 0)
                        return json{{"error", "cam_extract: the section at z=" + std::to_string(z) +
                                                  " has " + std::to_string(open) +
                                                  " boundary chain(s) that do not close"}};
                }
            out["levels"] = levels;
        } else if (kind == "holes") {
            json h = holes_json(L.shapes, zmax);
            out["points"] = h["points"]; out["holes"] = h["holes"];
        } else if (kind == "walls") {
            out["rails"] = walls_json(L.shapes, defl);
        } else if (kind == "wrap") {
            out.update(wrap_json(L.shapes, defl));
        } else if (kind == "profile") {
            json bore;
            out["profile"] = profile_json(L.shapes, defl, &bore);
            if (!bore.empty()) out["bore_profile"] = bore;
        } else {  // "all"
            add_stock();
            out["mesh"] = mesh_json(L.shapes, defl);
            json h = holes_json(L.shapes, zmax);
            out["points"] = h["points"]; out["holes"] = h["holes"];
        }
    } catch (const std::exception& e) {
        return json{{"error", std::string("cam_extract failed: ") + e.what()}};
    }
    return out;
}

}  // namespace cam
}  // namespace chudware
