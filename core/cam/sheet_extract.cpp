// core/cam/sheet_extract.cpp — the OCCT half of sheet-metal CAM: a part's developed
// blank -> aicad.sheet_flat/1 plain data (outline, holes, bends) for the OCCT-free
// planner in cam/sheet_metal.cpp. Lives with the other extraction adapters in
// chudware_doc; see cam/extract.h.
#include "cam/extract.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Tool.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <GProp_GProps.hxx>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>

#include "doc/past_meshes.h"
#include "doc/session.h"
#include "geom/booleans.h"
#include "materials/materials.h"

namespace chudware {
namespace cam {

namespace {

using nlohmann::json;
struct V3 { double x = 0, y = 0, z = 0; };
using Pt = std::array<double, 2>;

double dot3(const V3& a, const V3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

V3 unit(V3 a) {
    const double l = std::sqrt(dot3(a, a));
    return l > 1e-30 ? V3{a.x / l, a.y / l, a.z / l} : V3{0, 0, 1};
}

V3 cross(const V3& a, const V3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

double signed_area(const std::vector<Pt>& p) {
    double a = 0;
    for (std::size_t i = 0, n = p.size(); i < n; ++i)
        a += p[i][0] * p[(i + 1) % n][1] - p[(i + 1) % n][0] * p[i][1];
    return a / 2;
}

// One closed loop of a planar wire, chord tolerance `tol`, projected on (u, v).
std::vector<Pt> wire_loop(const TopoDS_Wire& wire, const V3& u, const V3& v, double tol) {
    std::vector<Pt> loop;
    auto push = [&](const gp_Pnt& p) {
        const V3 q{p.X(), p.Y(), p.Z()};
        const Pt pt{dot3(q, u), dot3(q, v)};
        if (loop.empty() || std::hypot(loop.back()[0] - pt[0], loop.back()[1] - pt[1]) > 1e-7)
            loop.push_back(pt);
    };
    for (BRepTools_WireExplorer wx(wire); wx.More(); wx.Next()) {
        const TopoDS_Edge& e = wx.Current();
        BRepAdaptor_Curve curve(e);
        GCPnts_TangentialDeflection disc(curve, 0.1, tol);
        const int n = disc.NbPoints();
        if (n < 2) continue;
        if (e.Orientation() == TopAbs_REVERSED)
            for (int i = n; i >= 1; --i) push(disc.Value(i));
        else
            for (int i = 1; i <= n; ++i) push(disc.Value(i));
    }
    if (loop.size() > 1 && std::hypot(loop.front()[0] - loop.back()[0],
                                      loop.front()[1] - loop.back()[1]) <= 1e-7)
        loop.pop_back();
    return loop;
}

json to_json(const std::vector<Pt>& loop, double dx, double dy) {
    json a = json::array();
    for (const auto& p : loop) a.push_back({p[0] - dx, p[1] - dy});
    return a;
}

}  // namespace

static json sheet_flat(const std::string& doc_id, const json& params) {
    const doc::UnlockedShapeUse reading;
    TopoDS_Shape flat;
    json meta;
    json snap;
    try {
        snap = doc::doc_sheet_metal_flat_snapshot(doc_id, flat, meta);
    } catch (const doc::OpError& e) {
        return {{"error", e.what()}, {"code", e.code}};
    }
    const double tol = params.value("tolerance", 0.01);
    if (!(tol > 0)) return {{"error", "tolerance must be > 0"}, {"code", "invalid_op"}};

    // The flat frame: +Z along the base normal, X/Y as the flat DXF export lays it out.
    V3 n{0, 0, 1};
    if (meta.contains("n_base") && meta["n_base"].is_array() && meta["n_base"].size() == 3)
        n = unit({meta["n_base"][0].get<double>(), meta["n_base"][1].get<double>(),
                  meta["n_base"][2].get<double>()});
    const V3 seed = std::fabs(n.x) < 0.9 ? V3{1, 0, 0} : V3{0, 1, 0};
    const V3 u = unit(cross(seed, n));
    const V3 v = cross(n, u);

    const TopoDS_Shape solid = ::geom::unify_same_domain(flat);
    TopoDS_Face broad;
    double best = -1;
    for (TopExp_Explorer ex(solid, TopAbs_FACE); ex.More(); ex.Next()) {
        const TopoDS_Face f = TopoDS::Face(ex.Current());
        BRepAdaptor_Surface surf(f);
        if (surf.GetType() != GeomAbs_Plane) continue;
        const gp_Dir d = surf.Plane().Axis().Direction();
        if (std::fabs(d.X() * n.x + d.Y() * n.y + d.Z() * n.z) < 0.99) continue;
        GProp_GProps g;
        BRepGProp::SurfaceProperties(f, g);
        if (g.Mass() > best) { best = g.Mass(); broad = f; }
    }
    if (broad.IsNull())
        return {{"error", "the flat pattern has no face parallel to the sheet"}, {"code", "export_failed"}};

    const TopoDS_Wire outer_wire = BRepTools::OuterWire(broad);
    std::vector<Pt> outer = wire_loop(outer_wire, u, v, tol);
    std::vector<std::vector<Pt>> holes;
    for (TopExp_Explorer wx(broad, TopAbs_WIRE); wx.More(); wx.Next()) {
        const TopoDS_Wire w = TopoDS::Wire(wx.Current());
        if (w.IsSame(outer_wire)) continue;
        auto loop = wire_loop(w, u, v, tol);
        if (loop.size() < 3) continue;
        if (signed_area(loop) > 0) std::reverse(loop.begin(), loop.end());
        holes.push_back(std::move(loop));
    }
    if (outer.size() < 3) return {{"error", "the flat pattern outline is empty"}, {"code", "export_failed"}};
    if (signed_area(outer) < 0) std::reverse(outer.begin(), outer.end());

    // Origin at the blank's lower-left corner with the sheet resting on Z = 0.
    double x0 = outer[0][0], y0 = outer[0][1];
    for (const auto& p : outer) { x0 = std::min(x0, p[0]); y0 = std::min(y0, p[1]); }
    double z0 = 1e300, z1 = -1e300;
    for (TopExp_Explorer vx(solid, TopAbs_VERTEX); vx.More(); vx.Next()) {
        const gp_Pnt p = BRep_Tool::Pnt(TopoDS::Vertex(vx.Current()));
        const double z = dot3({p.X(), p.Y(), p.Z()}, n);
        z0 = std::min(z0, z);
        z1 = std::max(z1, z);
    }
    const double thickness = meta.value("thickness", z1 - z0);

    json bends = json::array();
    int index = 0;
    for (const auto& b : meta.value("bends", json::array())) {
        const auto& line = b["line"];
        auto flat2 = [&](const json& p) {
            const V3 q{p[0].get<double>(), p[1].get<double>(), p[2].get<double>()};
            return json::array({dot3(q, u) - x0, dot3(q, v) - y0});
        };
        bends.push_back({{"id", "B" + std::to_string(++index)},
                         {"feature_id", b.value("feature_id", std::string())},
                         {"line", json::array({flat2(line[0]), flat2(line[1])})},
                         {"direction", b.value("up", true) ? "up" : "down"},
                         {"angle_deg", b["angle_deg"]},
                         {"inner_radius", b["inner_radius"]},
                         {"bend_allowance", b["bend_allowance"]}});
    }

    const std::string material = snap.value("material", std::string());
    json uts = nullptr;
    std::string cam_material;
    if (!material.empty()) {
        const json record = materials::get(material);
        if (record.is_object() && record.contains("mechanical") &&
            record["mechanical"].contains("ultimate_mpa") &&
            record["mechanical"]["ultimate_mpa"].is_number())
            uts = record["mechanical"]["ultimate_mpa"];
        cam_material = materials::cam_material_id(material);
    }
    json holes_j = json::array();
    for (const auto& h : holes) holes_j.push_back(to_json(h, x0, y0));
    // flat (x, y, z) -> model: origin + x * x_dir + y * y_dir + z * z_dir
    const V3 o{u.x * x0 + v.x * y0 + n.x * z0, u.y * x0 + v.y * y0 + n.y * z0,
               u.z * x0 + v.z * y0 + n.z * z0};
    return {{"schema", "aicad.sheet_flat/1"},
            {"doc_id", doc_id},
            {"auto_flattened", snap["auto_flattened"]},
            {"flat_feature_id", snap["feature_id"]},
            {"thickness", thickness},
            {"material", material},
            {"cam_material", cam_material},
            {"uts_mpa", uts},
            {"outer", to_json(outer, x0, y0)},
            {"holes", holes_j},
            {"bends", bends},
            {"frame", {{"origin", {o.x, o.y, o.z}}, {"x_dir", {u.x, u.y, u.z}},
                       {"y_dir", {v.x, v.y, v.z}}, {"z_dir", {n.x, n.y, n.z}}}}};
}

json cam_sheet_metal_flat_extract(const std::string& doc_id, const json& params) {
    try {
        return sheet_flat(doc_id, params);
    } catch (const Standard_Failure& e) {
        const char* message = e.GetMessageString();
        return {{"error", std::string("flat pattern extraction failed: ") + (message ? message : "OCCT error")},
                {"code", "export_failed"}};
    } catch (const std::exception& e) {
        return {{"error", std::string("flat pattern extraction failed: ") + e.what()},
                {"code", "export_failed"}};
    }
}

}  // namespace cam
}  // namespace chudware
