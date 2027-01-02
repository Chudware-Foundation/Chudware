// 2D drawing projection via OCCT HLR — see drawing.h. Port of engine/doc/drawing.py.

#include "doc/drawing.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <future>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <variant>

#include <BRep_Builder.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepGProp.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <IMeshData_Status.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepTools.hxx>
#include <BRepTopAdaptor_MapOfShapeTool.hxx>
#include <BRepTopAdaptor_Tool.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <GProp_GProps.hxx>
#include <GeomAbs_CurveType.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <HLRAlgo_EdgeIterator.hxx>
#include <HLRAlgo_EdgesBlock.hxx>
#include <HLRAlgo_Projector.hxx>
#include <HLRBRep.hxx>
#include <HLRBRep_Algo.hxx>
#include <HLRBRep_Data.hxx>
#include <HLRBRep_EdgeData.hxx>
#include <HLRBRep_FaceData.hxx>
#include <HLRBRep_FaceIterator.hxx>
#include <HLRBRep_Hider.hxx>
#include <HLRBRep_PolyAlgo.hxx>
#include <HLRBRep_PolyHLRToShape.hxx>
#include <HLRBRep_ShapeBounds.hxx>
#include <HLRTopoBRep_Data.hxx>
#include <HLRTopoBRep_OutLiner.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <Standard_Handle.hxx>
#include <TopAbs.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_DataMapOfShapeShape.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_TShape.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_XYZ.hxx>

#include "doc/hlr_pairs.h"
#include "doc/picks.h"
#include "util/thread_pool.h"

using nlohmann::json;

namespace chudware::doc {

namespace {

#ifndef CHUDWARE_PI
#define CHUDWARE_PI 3.14159265358979323846
#endif

using Vec3 = std::array<double, 3>;

Vec3 normalize(Vec3 v) {
    double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (n < 1e-30) n = 1.0;
    return {v[0] / n, v[1] / n, v[2] / n};
}

Vec3 cross(const Vec3& a, const Vec3& b) {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0]};
}

double dot(const Vec3& a, const Vec3& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// orientation -> (view_dir, screen_x) per contracts/doc_schema.md §8 "Orientation -> projection
// direction": view_dir is the line of sight (eye -> model), screen_x the sheet +x axis. The
// sheet +y axis is screen_x x view_dir (hlr_frame), so front/back/left/right read +Z up, top
// reads +Y up and bottom -Y up.
bool orient_axes(const std::string& orientation, Vec3& view_dir, Vec3& screen_x) {
    if (orientation == "front") {
        view_dir = {0, 1, 0};
        screen_x = {1, 0, 0};
    } else if (orientation == "back") {
        view_dir = {0, -1, 0};
        screen_x = {-1, 0, 0};
    } else if (orientation == "top") {
        view_dir = {0, 0, -1};
        screen_x = {1, 0, 0};
    } else if (orientation == "bottom") {
        view_dir = {0, 0, 1};
        screen_x = {1, 0, 0};
    } else if (orientation == "right") {
        view_dir = {-1, 0, 0};
        screen_x = {0, 1, 0};
    } else if (orientation == "left") {
        view_dir = {1, 0, 0};
        screen_x = {0, -1, 0};
    } else if (orientation == "iso") {
        // Eye at (1,1,1) -> view dir = -(1,1,1) normalized; screen_x = dir x up, the
        // horizontal that leaves world +Z pointing up the sheet.
        Vec3 d = normalize({-1, -1, -1});
        Vec3 up = {0, 0, 1};
        Vec3 sx = normalize(cross(d, up));
        view_dir = d;
        screen_x = sx;
    } else {
        return false;
    }
    return true;
}

// The HLR frame for a line of sight. HLRAlgo_Projector puts the eye on the +Z side of its
// frame and projects onto (X, Z x X), so Z must point back at the eye (-view_dir): the drawn
// sheet +y is then screen_x x view_dir, and what is visible is what faces the viewer.
gp_Ax2 hlr_frame(const Vec3& view_dir, const Vec3& screen_x) {
    return gp_Ax2(gp_Pnt(0, 0, 0), gp_Dir(-view_dir[0], -view_dir[1], -view_dir[2]),
                  gp_Dir(screen_x[0], screen_x[1], screen_x[2]));
}

// Discretize one projected (2D, z~0) edge into a list of [x,y] sheet points: lines stay 2-point,
// curves use GCPnts_TangentialDeflection plus the points where they reach farthest in x or y,
// which is where the size of a round outline is measured.
std::vector<std::array<double, 2>> edge_to_polyline(const TopoDS_Edge& edge,
                                                    double lin_defl, double ang_defl) {
    std::vector<std::array<double, 2>> pts;
    BRepAdaptor_Curve ad(edge);
    if (ad.GetType() == GeomAbs_Line) {
        gp_Pnt a = ad.Value(ad.FirstParameter());
        gp_Pnt b = ad.Value(ad.LastParameter());
        pts.push_back({a.X(), a.Y()});
        pts.push_back({b.X(), b.Y()});
    } else {
        try {
            GCPnts_TangentialDeflection disc(ad, lin_defl, ang_defl);
            // The direction of travel at `u`, as signs; 0 where the point itself is an extreme.
            const auto heading = [&](double u) {
                gp_Pnt p;
                gp_Vec v;
                ad.D1(u, p, v);
                const double still = 1e-9 * v.Magnitude();
                const auto sign = [&](double d) { return d > still ? 1 : d < -still ? -1 : 0; };
                return std::array<int, 2>{sign(v.X()), sign(v.Y())};
            };
            std::array<int, 2> from = heading(disc.Parameter(1));
            for (int i = 1; i <= disc.NbPoints(); ++i) {
                gp_Pnt p = disc.Value(i);
                if (i > 1) {
                    const std::array<int, 2> to = heading(disc.Parameter(i));
                    std::vector<double> turns;
                    for (std::size_t axis = 0; axis < 2; ++axis) {
                        if (from[axis] * to[axis] >= 0) continue;
                        double lo = disc.Parameter(i - 1), hi = disc.Parameter(i);
                        for (int k = 0; k < 40; ++k) {
                            const double mid = 0.5 * (lo + hi);
                            (heading(mid)[axis] == from[axis] ? lo : hi) = mid;
                        }
                        turns.push_back(0.5 * (lo + hi));
                    }
                    if (turns.size() == 2 && turns[0] > turns[1]) std::swap(turns[0], turns[1]);
                    for (const double u : turns) {
                        const gp_Pnt q = ad.Value(u);
                        pts.push_back({q.X(), q.Y()});
                    }
                    from = to;
                }
                pts.push_back({p.X(), p.Y()});
            }
        } catch (...) {
            gp_Pnt a = ad.Value(ad.FirstParameter());
            gp_Pnt b = ad.Value(ad.LastParameter());
            pts.push_back({a.X(), a.Y()});
            pts.push_back({b.X(), b.Y()});
        }
    }
    return pts;
}

// Every edge in an HLR result compound -> scaled, positioned 2D polylines.
// Mirrors _compound_polylines. A null/empty compound yields none.
void compound_polylines(const TopoDS_Shape& compound, double scale,
                        std::array<double, 2> position, double lin_defl,
                        double ang_defl,
                        std::vector<std::vector<std::array<double, 2>>>& out) {
    if (compound.IsNull()) return;
    TopTools_IndexedMapOfShape emap;
    TopExp::MapShapes(compound, TopAbs_EDGE, emap);
    double px = position[0], py = position[1];
    for (int i = 1; i <= emap.Extent(); ++i) {
        TopoDS_Edge edge = TopoDS::Edge(emap.FindKey(i));
        double s = scale > 1e-6 ? scale : 1e-6;
        auto raw = edge_to_polyline(edge, lin_defl / s, ang_defl);
        if (raw.size() < 2) continue;
        std::vector<std::array<double, 2>> pl;
        pl.reserve(raw.size());
        for (const auto& p : raw)
            pl.push_back({p[0] * scale + px, p[1] * scale + py});
        out.push_back(std::move(pl));
    }
}

// A drawn circular edge -> an analytic arc entity in sheet mm (mirrors _compound_arcs per
// edge). False for any other curve type.
bool edge_arc(const TopoDS_Edge& edge, double scale, std::array<double, 2> position,
              const std::string& layer, json& arc) {
    double r, fp, lp, cx0, cy0;
    try {
        BRepAdaptor_Curve ad(edge);
        if (ad.GetType() != GeomAbs_Circle) return false;
        gp_Circ circ = ad.Circle();
        gp_Pnt loc = circ.Location();
        r = circ.Radius();
        fp = ad.FirstParameter();
        lp = ad.LastParameter();
        cx0 = loc.X();
        cy0 = loc.Y();
    } catch (...) {
        return false;
    }
    double span = lp - fp;
    arc = json{
        {"center", json::array({cx0 * scale + position[0], cy0 * scale + position[1]})},
        {"radius", r * scale},
        {"start_angle", fp},
        {"end_angle", lp},
        {"span", span},
        {"closed", std::fabs(std::fabs(span) - 2.0 * CHUDWARE_PI) < 1e-6},
        {"layer", layer},
    };
    return true;
}

}  // namespace

// One edge an HLR extraction pass drew, with the HLRBRep_Data edge index it was drawn from. An
// open drawing keeps all those of its views, and an edge of the kernel takes a kilobyte.
struct HlrPiece {
    std::variant<std::array<std::array<double, 2>, 2>, TopoDS_Edge> line;  // the ends of a straight one
    int ie = 0;
};

// What source_json writes as the provenance record of a line.
struct LineSource {
    enum Kind { none, edge, outline, section } kind = none;
    int body = 0;
    int id = 0;  // of the face, unless the kind is `edge`
};

struct ViewLines {
    std::vector<HlrPiece> sharp, outline, smooth, hidden_sharp, hidden_outline;
    std::vector<LineSource> src;  // [HlrPiece::ie]
};

namespace {

// Port of HLRBRep_HLRToShape::InternalCompound(typ, visible, <whole data structure>, 2D)
// with DrawFace/DrawEdge inlined (OCCT 7.9 HLRBRep_HLRToShape.cxx). HLRToShape builds the
// same edges in the same order but throws away the data-edge index each one came from, and
// that index is the only route from a drawn line back to the model edge. typ: 5 sharp
// (VCompound/HCompound), 2 outline (OutLine*Compound), 3 smooth G1 (Rg1Line*Compound).
void hlr_pieces(const Handle(HLRBRep_Data)& ds, int typ, bool visible,
                std::vector<HlrPiece>& out) {
    if (ds.IsNull()) return;
    ds->Projector().Scaled(Standard_True);
    const int ne = ds->NbEdges();
    const int nf = ds->NbFaces();
    for (int ie = 1; ie <= ne; ++ie) {
        HLRBRep_EdgeData& ed = ds->EDataArray().ChangeValue(ie);
        if (ed.Selected() && !ed.Vertical()) {
            ed.Used(Standard_False);
            ed.HideCount(0);
        } else {
            ed.Used(Standard_True);
        }
    }
    const auto add = [&](const TopoDS_Edge& edge, int ie) {
        if (edge.IsNull()) return;
        if (BRepAdaptor_Curve(edge).GetType() != GeomAbs_Line) {
            out.push_back({edge, ie});
            return;
        }
        const auto ends = edge_to_polyline(edge, 0.0, 0.0);
        out.push_back({std::array<std::array<double, 2>, 2>{ends[0], ends[1]}, ie});
    };
    auto draw = [&](HLRBRep_EdgeData& ed, int ie, bool in_face) {
        bool todraw = in_face;
        if (!in_face) {
            if (typ == 3) todraw = ed.Rg1Line() && !ed.RgNLine();
            else if (typ == 4) todraw = ed.RgNLine();
            else todraw = !ed.Rg1Line();
        }
        if (!todraw) return;
        Standard_Real sta, end;
        Standard_ShortReal tolsta, tolend;
        HLRAlgo_EdgeIterator it;
        if (visible) {
            for (it.InitVisible(ed.Status()); it.MoreVisible(); it.NextVisible()) {
                it.Visible(sta, tolsta, end, tolend);
                add(HLRBRep::MakeEdge(ed.Geometry(), sta, end), ie);
            }
        } else {
            for (it.InitHidden(ed.Status()); it.MoreHidden(); it.NextHidden()) {
                it.Hidden(sta, tolsta, end, tolend);
                add(HLRBRep::MakeEdge(ed.Geometry(), sta, end), ie);
            }
        }
    };
    for (int iface = 1; iface <= nf; ++iface) {
        HLRBRep_FaceIterator itf;
        for (itf.InitEdge(ds->FDataArray().ChangeValue(iface)); itf.MoreEdge(); itf.NextEdge()) {
            const int ie = itf.Edge();
            HLRBRep_EdgeData& edf = ds->EDataArray().ChangeValue(ie);
            if (edf.Used()) continue;
            bool todraw;
            if (typ == 1) todraw = itf.IsoLine();
            else if (typ == 2) todraw = itf.Internal();
            else if (typ == 3) todraw = edf.Rg1Line() && !edf.RgNLine() && !itf.OutLine();
            else if (typ == 4) todraw = edf.RgNLine() && !itf.OutLine();
            else todraw = !(itf.IsoLine() || itf.Internal() || (edf.Rg1Line() && !itf.OutLine()));
            if (todraw) {
                draw(edf, ie, true);
                edf.Used(Standard_True);
            } else if ((typ > 4 || typ == 2) && edf.Rg1Line() && !itf.OutLine()) {
                // A smooth edge gets a second chance through its other face.
                const int hc = edf.HideCount();
                if (hc > 0) edf.Used(Standard_True);
                else edf.HideCount(hc + 1);
            } else {
                edf.Used(Standard_True);
            }
        }
    }
    if (typ >= 3)
        for (int ie = 1; ie <= ne; ++ie) {
            HLRBRep_EdgeData& ed = ds->EDataArray().ChangeValue(ie);
            if (ed.Used()) continue;
            draw(ed, ie, false);
            ed.Used(Standard_True);
        }
    ds->Projector().Scaled(Standard_False);
}

// Where one projected body came from: the SOURCE body's sub-shape maps (1-based ids, the
// numbering doc_query stamps as `topo`) and, for a section's cut body, the boolean history
// from each rebuilt cut sub-shape to the source sub-shape it replaces. Sub-shapes the cut did
// not touch keep their identity and are found in the maps directly.
struct BodyTrace {
    int body = 0;  // 1-based source body ordinal (doc_query `body`)
    TopTools_IndexedMapOfShape edges, faces;
    TopTools_DataMapOfShapeShape origin;
    // A section cut's new edges on the cut plane -> the source face the plane cut through.
    TopTools_DataMapOfShapeShape cut_face;
};

void fill_trace(BodyTrace& tr, const TopoDS_Shape& source, int body) {
    tr.body = body;
    if (source.IsNull()) return;
    TopExp::MapShapes(source, TopAbs_EDGE, tr.edges);
    TopExp::MapShapes(source, TopAbs_FACE, tr.faces);
}

std::vector<BodyTrace> traces_of(const std::vector<TopoDS_Shape>& shapes) {
    std::vector<BodyTrace> traces(shapes.size());
    for (std::size_t i = 0; i < shapes.size(); ++i)
        fill_trace(traces[i], shapes[i], static_cast<int>(i) + 1);
    return traces;
}

int traced_id(const TopoDS_Shape& s, const TopTools_IndexedMapOfShape& ids, const BodyTrace& tr) {
    int id = ids.FindIndex(s);
    if (id == 0 && tr.origin.IsBound(s)) id = ids.FindIndex(tr.origin.Find(s));
    return id;
}

json sid_at(const std::vector<std::string>& sids, int id) {
    if (id < 1 || id > static_cast<int>(sids.size()) || sids[id - 1].empty()) return json(nullptr);
    return json(sids[id - 1]);
}

// The provenance record documented on project_view (drawing.h).
json source_json(const LineSource& line, const std::vector<SourceTopology>* topology) {
    if (line.kind == LineSource::none) return json(nullptr);
    const bool is_edge = line.kind == LineSource::edge;
    const int id = line.id;
    json src = {{"kind", is_edge ? "edge" : line.kind == LineSource::section ? "section" : "outline"},
                {"body", line.body}, {is_edge ? "edge_id" : "face_id", id}};
    const auto index = static_cast<std::size_t>(line.body - 1);
    if (!topology || index >= topology->size()) return src;
    const SourceTopology* topo = &(*topology)[index];
    src["sid"] = sid_at(is_edge ? topo->edge_sids : topo->face_sids, id);
    json face_ids = json::array();
    if (!is_edge)
        face_ids.push_back(id);
    else if (id <= static_cast<int>(topo->edge_faces.size()))
        for (int f : topo->edge_faces[id - 1]) face_ids.push_back(f);
    json face_sids = json::array();
    for (const json& f : face_ids) face_sids.push_back(sid_at(topo->face_sids, f.get<int>()));
    src["face_ids"] = std::move(face_ids);
    src["face_sids"] = std::move(face_sids);
    return src;
}

// The source face a section cut-plane edge lies on. None when `e` is not one of the cut's
// generated edges.
LineSource cut_face_ref(const TopoDS_Shape& e, const BodyTrace& tr) {
    if (e.IsNull() || !tr.cut_face.IsBound(e)) return {};
    const int id = tr.faces.FindIndex(tr.cut_face.Find(e));
    return id == 0 ? LineSource{} : LineSource{LineSource::section, tr.body, id};
}

// Source of one HLR outliner edge. The outliner keeps every source edge it did not split (same
// TShape) and records the rest in its NewSOldS history: a split piece -> its source edge, a
// silhouette / internal outline -> the source face it lies on. None when neither leads to the
// source (an edge the section cut generated on its plane).
LineSource trace_edge(const TopoDS_Shape& e, const HLRTopoBRep_Data& tds, const BodyTrace& tr) {
    if (const int id = traced_id(e, tr.edges, tr)) return {LineSource::edge, tr.body, id};
    const LineSource cut = cut_face_ref(e, tr);
    if (cut.kind != LineSource::none) return cut;
    const TopoDS_Shape old = tds.NewSOldS(e);
    if (old.IsNull() || old.IsSame(e)) return {};
    if (old.ShapeType() == TopAbs_EDGE) {
        if (const int id = traced_id(old, tr.edges, tr)) return {LineSource::edge, tr.body, id};
        return cut_face_ref(old, tr);
    } else if (old.ShapeType() == TopAbs_FACE) {
        if (const int id = traced_id(old, tr.faces, tr)) return {LineSource::outline, tr.body, id};
    }
    return {};
}

struct HlrLayers {
    std::vector<std::vector<std::array<double, 2>>> visible, hidden;
    json visible_src = json::array();
    json hidden_src = json::array();
    json arcs = json::array();
};

struct LoadedView {
    Handle(HLRBRep_Algo) algo;
    BRepTopAdaptor_MapOfShapeTool tools;  // the point tests of its faces
    bool outlined = true;                 // every shape has its outlines
    std::vector<int> front;               // see find_fronts
    std::vector<int> bodies;              // the body of each shape in `algo`
    std::unique_ptr<EdgePairs> pairs;     // once updated; null when the kernel keeps them

    void update() { pairs = EdgePairs::update(*algo); }
};

// For each body, another of the same part that stands exactly in front of it along the line of
// sight, or -1. The two draw the same lines, and the one behind neither shows where the other
// does not nor hides anything the other leaves in sight, so its lines need no search of their
// own. The kernel takes very long over the edges of such bodies, which all coincide.
std::vector<int> find_fronts(const std::vector<TopoDS_Shape>& shapes, const gp_Ax2& ax) {
    struct Row {
        gp_Trsf place;
        TopAbs_Orientation orientation;
        int first;
        double depth;
    };
    const gp_XYZ eye = ax.Direction().XYZ();
    const auto in_line = [&](const gp_Trsf& a, const gp_Trsf& b) {
        for (int r = 1; r <= 3; ++r)
            for (int c = 1; c <= 3; ++c)
                if (std::fabs(a.Value(r, c) - b.Value(r, c)) > 1e-10) return false;
        const gp_XYZ apart = b.TranslationPart() - a.TranslationPart();
        return (apart - eye * apart.Dot(eye)).Modulus() <= Precision::Confusion();
    };
    std::unordered_map<const TopoDS_TShape*, std::vector<int>> of_part;
    std::vector<Row> rows;
    std::vector<int> row(shapes.size(), -1), front(shapes.size(), -1);
    for (std::size_t i = 0; i < shapes.size(); ++i) {
        if (shapes[i].IsNull()) continue;
        const gp_Trsf place = shapes[i].Location().Transformation();
        const double depth = place.TranslationPart().Dot(eye);
        std::vector<int>& same = of_part[shapes[i].TShape().get()];
        for (const int k : same)
            if (rows[k].orientation == shapes[i].Orientation() && in_line(rows[k].place, place)) {
                row[i] = k;
                break;
            }
        if (row[i] < 0) {
            row[i] = static_cast<int>(rows.size());
            same.push_back(row[i]);
            rows.push_back({place, shapes[i].Orientation(), static_cast<int>(i), depth});
        } else if (depth > rows[row[i]].depth) {
            rows[row[i]].first = static_cast<int>(i);
            rows[row[i]].depth = depth;
        }
    }
    for (std::size_t i = 0; i < shapes.size(); ++i)
        if (row[i] >= 0 && rows[row[i]].first != static_cast<int>(i)) front[i] = rows[row[i]].first;
    return front;
}

// Whether the kernel finds the outlines of every face in closed form.
bool closed_form_outlines(const TopoDS_Shape& shape) {
    for (TopExp_Explorer face(shape, TopAbs_FACE); face.More(); face.Next()) {
        switch (BRepAdaptor_Surface(TopoDS::Face(face.Current()), Standard_False).GetType()) {
            case GeomAbs_Plane: case GeomAbs_Cylinder: case GeomAbs_Cone: case GeomAbs_Sphere: break;
            default: return false;
        }
    }
    return true;
}

// The outlines of one view of the shapes, while they are searched.
struct OutlineSearch {
    struct Outlined {
        Handle(HLRTopoBRep_OutLiner) outliner;
        BRepTopAdaptor_MapOfShapeTool tools;
        bool tried = false, failed = false;
    };
    HLRAlgo_Projector projector;
    std::vector<int> front;       // see find_fronts
    std::vector<Outlined> found;  // of the bodies with nothing there

    void fill(Outlined& o, BRepTopAdaptor_MapOfShapeTool& tools) const {
        o.tried = true;
        try {
            o.outliner->Fill(projector, tools, 0);
        } catch (const Standard_Failure&) {
            o.failed = true;  // Update() tries once more, and leaves the shape out
        }
    }
};

// Starts the outlines of `shapes` seen along `ax`: on the pool, those of the shapes that have
// them in closed form. The kernel's search on any other surface keeps the bounds of the face it
// samples in plain globals (Contap_HContTool), so load_outlines finds those one at a time.
OutlineSearch search_outlines(const std::vector<TopoDS_Shape>& shapes, const gp_Ax2& ax) {
    OutlineSearch search{HLRAlgo_Projector(ax), find_fronts(shapes, ax),
                         std::vector<OutlineSearch::Outlined>(shapes.size())};
    chudware::pool::shared().parallel_for(static_cast<int>(shapes.size()), [&](int i) {
        if (search.front[i] >= 0) return;
        OutlineSearch::Outlined& o = search.found[i];
        o.outliner = new HLRTopoBRep_OutLiner(shapes[i]);
        try {
            if (!closed_form_outlines(shapes[i])) return;
        } catch (const Standard_Failure&) {
            return;
        }
        search.fill(o, o.tools);
    });
    return search;
}

// Finds the outlines still missing and makes the view ready for Update(). Call it on one thread
// at a time. Update() would find the outlines itself, but keep the point tests out of reach.
// Nothing after it searches contours, unless a shape failed here.
LoadedView load_outlines(OutlineSearch search) {
    LoadedView view;
    view.algo = new HLRBRep_Algo();
    for (std::size_t i = 0; i < search.found.size(); ++i) {
        if (search.front[i] >= 0) continue;
        OutlineSearch::Outlined& o = search.found[i];
        if (!o.tried) search.fill(o, view.tools);
        for (BRepTopAdaptor_MapOfShapeTool::Iterator tool(o.tools); tool.More(); tool.Next())
            if (!view.tools.IsBound(tool.Key())) view.tools.Bind(tool.Key(), tool.Value());
        if (o.failed) view.outlined = false;
        view.algo->Load(o.outliner);
        view.bodies.push_back(static_cast<int>(i));
    }
    view.front = std::move(search.front);
    view.algo->Projector(search.projector);
    return view;
}

// The order HLRBRep_InternalAlgo::HideSelected takes the faces in: simple surfaces first, then
// large faces. Its sort is not stable, so this is the same heap sort.
std::vector<int> hiding_order(HLRBRep_Data& ds) {
    const int nf = ds.NbFaces();
    std::vector<int> rank(static_cast<std::size_t>(nf) + 1), order(rank.size());
    std::vector<double> size(rank.size());
    for (int f = 1; f <= nf; ++f) {
        HLRBRep_FaceData& fd = ds.FDataArray().ChangeValue(f);
        rank[f] = fd.Plane() ? 10 : fd.Cylinder() ? 9 : fd.Cone() ? 8 : fd.Sphere() ? 7
                  : fd.Torus() ? 6 : 0;
        if (fd.Cut()) rank[f] -= 10;
        if (fd.Side()) rank[f] -= 100;
        if (fd.WithOutL()) rank[f] -= 20;
        size[f] = fd.Size();
        order[f] = f;
    }
    if (nf <= 2) return order;
    const auto before = [&](int a, int b) {
        return rank[a] > rank[b] || (rank[a] == rank[b] && size[a] > size[b]);
    };
    for (int l = (nf >> 1) + 1, last = nf;;) {
        int face;
        if (l > 1) {
            face = order[--l];
        } else {
            face = order[last];
            order[last] = order[1];
            if (--last == 1) {
                order[1] = face;
                return order;
            }
        }
        int i = l;
        for (int k = 2 * l; k <= last; k *= 2) {
            if (k < last && before(order[k], order[k + 1])) ++k;
            if (!before(face, order[k])) break;
            order[i] = order[k];
            i = k;
        }
        order[i] = face;
    }
}

// Whether the bounds of two shapes, or of an edge and a face, meet as the kernel decides it
// (HLRBRep_InternalAlgo::Hide(i, j), HLRBRep_Data::NextEdge).
// `behind` may lie in front of `front` only in the last direction, which is depth.
bool may_hide(const HLRAlgo_EdgesBlock::MinMaxIndices& behind,
              const HLRAlgo_EdgesBlock::MinMaxIndices& front) {
    const auto apart = [](int max, int min) { return ((max - min) & 0x80008000) != 0; };
    for (int k = 0; k < 8; ++k) {
        if (apart(front.Max[k], behind.Min[k])) return false;
        if (k < 6 && apart(behind.Max[k], front.Min[k])) return false;
    }
    return true;
}

// HLRBRep_InternalAlgo::Hide(), which sorts every face of the view again, and marks every edge
// and face, for each pair of bodies whose bounds meet. Once will do: the order never changes,
// and the marks only pick out the faces of one body.
void hide(LoadedView& view) {
    HLRBRep_Algo& algo = *view.algo;
    const Handle(HLRBRep_Data) ds = algo.DataStructure();
    if (ds.IsNull()) return;
    const int n = algo.NbShapes();
    // The kernel keeps the shapes in a linked list, too slow to search for every pair below.
    std::vector<HLRBRep_ShapeBounds*> shape(static_cast<std::size_t>(n) + 1);
    for (int i = 1; i <= n; ++i) shape[i] = &algo.ShapeBounds(i);
    const std::vector<int> order = hiding_order(*ds);
    std::vector<int> owner(order.size(), 0);
    for (int i = 1; i <= n; ++i) {
        int v1, v2, e1, e2, f1, f2;
        shape[i]->Bounds(v1, v2, e1, e2, f1, f2);
        for (int f = f1; f <= f2; ++f) owner[f] = i;
    }
    std::vector<std::vector<int>> hiding(static_cast<std::size_t>(n) + 1);  // faces, by shape
    for (std::size_t k = 1; k < order.size(); ++k)
        if (ds->FDataArray().ChangeValue(order[k]).Hiding())
            hiding[owner[order[k]]].push_back(order[k]);

    const auto meet = [&](int i, int j) { return may_hide(shape[i]->MinMax(), shape[j]->MinMax()); };
    const auto hide_behind = [&](int i, int j) {
        int v1, v2, e1, e2, f1, f2, e3, e4;
        shape[j]->Bounds(v1, v2, e3, e4, f1, f2);
        shape[i]->Bounds(v1, v2, e1, e2, f1, f2);
        if (e2 < e1) return;
        bool opened = false;
        ds->InitBoundSort(shape[i]->MinMax(), e1, e2);
        HLRBRep_Hider hider(ds);
        for (const int f : hiding[j]) {
            // The kernel prepares a face before it looks for edges the face can still hide. In
            // an assembly most have none: their edges are elsewhere, or hidden already.
            const auto& front = ds->FDataArray().ChangeValue(f).Wires()->MinMax();
            for (int e = e1; e <= e2; ++e) {
                HLRBRep_EdgeData& edge = ds->EDataArray().ChangeValue(e);
                if (edge.Status().AllHidden() || !may_hide(edge.MinMax(), front)) continue;
                if (view.pairs && !opened) view.pairs->open({e1, e2}, {e3, e4});
                opened = true;
                if (view.pairs) view.pairs->open_face(ds->FDataArray().ChangeValue(f));
                hider.Hide(f, view.tools);
                if (view.pairs) view.pairs->close_face();
                break;
            }
        }
        if (view.pairs && opened) view.pairs->close(i < j && meet(j, i));
    };
    algo.Select();
    algo.InitEdgeStatus();
    for (int i = 1; i <= n; ++i) hide_behind(i, i);
    for (int i = 1; i <= n; ++i)
        for (int j = 1; j <= n; ++j)
            if (i != j && meet(i, j)) hide_behind(i, j);
    view.pairs.reset();
}

// Gives every body with another in front of it (find_fronts) that one's lines, as its own edges.
// first[b] and last[b] are the data edges of body b.
void add_lines_behind(ViewLines& out, const std::vector<int>& front, const std::vector<int>& first,
                      const std::vector<int>& last, const std::vector<BodyTrace>& traces) {
    std::vector<std::vector<int>> behind(front.size());
    std::vector<int> shift(front.size(), 0), owner(out.src.size(), 0);
    for (std::size_t b = 0; b < front.size(); ++b)
        for (int e = first[b]; e <= last[b]; ++e) owner[e] = static_cast<int>(b);
    for (std::size_t b = 0; b < front.size(); ++b) {
        const int f = front[b];
        if (f < 0 || last[f] < first[f]) continue;
        behind[f].push_back(static_cast<int>(b));
        shift[b] = static_cast<int>(out.src.size()) - first[f];
        for (int e = first[f]; e <= last[f]; ++e) {
            LineSource src = out.src[e];
            if (src.kind != LineSource::none) src.body = traces[b].body;
            out.src.push_back(src);
            owner.push_back(static_cast<int>(b));
        }
    }
    for (auto* pieces : {&out.sharp, &out.outline, &out.smooth, &out.hidden_sharp,
                         &out.hidden_outline}) {
        for (std::size_t k = 0, n = pieces->size(); k < n; ++k) {
            const HlrPiece piece = (*pieces)[k];
            for (const int b : behind[owner[piece.ie]])
                pieces->push_back({piece.line, piece.ie + shift[b]});
        }
        std::stable_sort(pieces->begin(), pieces->end(), [&](const HlrPiece& a, const HlrPiece& b) {
            return owner[a.ie] < owner[b.ie];
        });
    }
}

// The lines a finished HLR left, each with its source (traces[b] routes body b back to its
// source).
ViewLines collect_lines(const LoadedView& view, const std::vector<BodyTrace>& traces) {
    const Handle(HLRBRep_Algo)& algo = view.algo;
    ViewLines out;
    Handle(HLRBRep_Data) ds = algo->DataStructure();
    if (ds.IsNull()) return out;

    out.src.resize(static_cast<std::size_t>(ds->NbEdges()) + 1);
    std::vector<int> first(traces.size(), 1), last(traces.size(), 0);
    const int nshapes = std::min(algo->NbShapes(), static_cast<int>(view.bodies.size()));
    for (int i = 1; i <= nshapes; ++i) {
        const std::size_t body = static_cast<std::size_t>(view.bodies[i - 1]);
        int v1, v2, e1, e2, f1, f2;
        algo->ShapeBounds(i).Bounds(v1, v2, e1, e2, f1, f2);
        const Handle(HLRTopoBRep_OutLiner)& outliner = algo->ShapeBounds(i).Shape();
        if (e2 < e1 || outliner.IsNull() || outliner->OutLinedShape().IsNull()) continue;
        first[body] = e1;
        last[body] = e2;
        // HLRBRep_ShapeToHLR::Load numbers a shape's data edges in exactly this map order,
        // offset by the shape's first edge index.
        TopTools_IndexedMapOfShape local;
        TopExp::MapShapes(outliner->OutLinedShape(), TopAbs_EDGE, local);
        for (int k = 1; k <= local.Extent() && e1 + k - 1 <= e2; ++k)
            out.src[static_cast<std::size_t>(e1 + k - 1)] =
                trace_edge(local(k), outliner->DataStructure(), traces[body]);
    }

    hlr_pieces(ds, 5, true, out.sharp);
    hlr_pieces(ds, 2, true, out.outline);
    hlr_pieces(ds, 3, true, out.smooth);
    hlr_pieces(ds, 5, false, out.hidden_sharp);
    hlr_pieces(ds, 2, false, out.hidden_outline);
    if (std::any_of(view.front.begin(), view.front.end(), [](int f) { return f >= 0; }))
        add_lines_behind(out, view.front, first, last, traces);
    return out;
}

// The lines of a view whose outlines are known; `updated` when its algo has been updated.
ViewLines finish_view(LoadedView& view, bool updated, const std::vector<BodyTrace>& traces) {
    if (!updated) view.update();
    hide(view);
    return collect_lines(view, traces);
}

// `lines` as sheet-mm polylines + analytic arcs, each carrying its source. Draws the sets
// project_view has always drawn: visible = sharp + outline + smooth-G1, hidden = sharp +
// outline; arcs from the sharp and outline sets of both layers.
void draw_lines(const ViewLines& lines, const std::vector<SourceTopology>* topology, double scale,
                std::array<double, 2> position, double lin_defl, double ang_defl, bool show_hidden,
                HlrLayers& out) {
    const double s = scale > 1e-6 ? scale : 1e-6;
    auto emit = [&](const std::vector<HlrPiece>& pieces, bool visible, bool with_arcs) {
        auto& pls = visible ? out.visible : out.hidden;
        json& srcs = visible ? out.visible_src : out.hidden_src;
        std::vector<std::vector<std::array<double, 2>>> points(pieces.size());
        const std::size_t block = 64;
        chudware::pool::shared().parallel_for(
            static_cast<int>((pieces.size() + block - 1) / block), [&](int b) {
                const std::size_t end = std::min(pieces.size(), (b + 1) * block);
                for (std::size_t i = b * block; i < end; ++i) {
                    if (const auto* ends = std::get_if<0>(&pieces[i].line))
                        points[i].assign(ends->begin(), ends->end());
                    else
                        points[i] = edge_to_polyline(std::get<1>(pieces[i].line), lin_defl / s, ang_defl);
                }
            });
        for (std::size_t i = 0; i < pieces.size(); ++i) {
            const HlrPiece& p = pieces[i];
            json src = source_json(lines.src[static_cast<std::size_t>(p.ie)], topology);
            auto& pl = points[i];
            if (pl.size() >= 2) {
                for (auto& q : pl) q = {q[0] * scale + position[0], q[1] * scale + position[1]};
                pls.push_back(std::move(pl));
                srcs.push_back(src);
            }
            json arc;
            const auto* curve = with_arcs ? std::get_if<1>(&p.line) : nullptr;
            if (curve && edge_arc(*curve, scale, position, visible ? "visible" : "hidden", arc)) {
                arc["src"] = std::move(src);
                out.arcs.push_back(std::move(arc));
            }
        }
    };
    emit(lines.sharp, true, true);
    emit(lines.outline, true, true);
    emit(lines.smooth, true, false);
    if (show_hidden) {
        emit(lines.hidden_sharp, false, true);
        emit(lines.hidden_outline, false, true);
    }
}

// bbox over all polyline points (+ extra polygon lists). Null when empty.
json bbox_of(const std::vector<std::vector<std::array<double, 2>>>& a,
             const std::vector<std::vector<std::array<double, 2>>>& b) {
    bool any = false;
    double minx = 0, miny = 0, maxx = 0, maxy = 0;
    auto scan = [&](const std::vector<std::vector<std::array<double, 2>>>& pls) {
        for (const auto& pl : pls)
            for (const auto& p : pl) {
                if (!any) {
                    minx = maxx = p[0];
                    miny = maxy = p[1];
                    any = true;
                } else {
                    minx = std::min(minx, p[0]);
                    miny = std::min(miny, p[1]);
                    maxx = std::max(maxx, p[0]);
                    maxy = std::max(maxy, p[1]);
                }
            }
    };
    scan(a);
    scan(b);
    if (!any) return json(nullptr);
    return json::array({minx, miny, maxx, maxy});
}

// Expand `bbox` so it reaches the TRUE analytic extent of each CLOSED circle in `arcs`.
// Curved edges are tessellated (GCPnts_TangentialDeflection) for the polylines, and the
// tessellation chords fall slightly INSIDE the real curve, so a bbox taken from polyline
// points alone undershoots a round face's extremes by up to the deflection (~0.05mm). That
// loss reads back as e.g. an 80mm cylinder height auto-dimensioning to 79.90. The arcs[]
// entities carry the exact center/radius, so for each full circle we widen the bbox to
// cx±r / cy±r — giving clean, integer-accurate projected dimensions. (D6)
void expand_bbox_with_arcs(json& bbox, const json& arcs) {
    if (!arcs.is_array() || arcs.empty()) return;
    bool any = bbox.is_array() && bbox.size() == 4;
    double minx = any ? bbox[0].get<double>() : 0.0;
    double miny = any ? bbox[1].get<double>() : 0.0;
    double maxx = any ? bbox[2].get<double>() : 0.0;
    double maxy = any ? bbox[3].get<double>() : 0.0;
    auto hit = [&](double x, double y) {
        if (!any) { minx = maxx = x; miny = maxy = y; any = true; return; }
        minx = std::min(minx, x); miny = std::min(miny, y);
        maxx = std::max(maxx, x); maxy = std::max(maxy, y);
    };
    // Only CLOSED circles: a full circle reaches cx±r and cy±r on all four sides. A partial
    // arc is drawn through the points where it reaches farthest (edge_to_polyline).
    for (const auto& arc : arcs) {
        if (!arc.is_object() || !arc.contains("center")) continue;
        if (!arc.value("closed", false)) continue;
        double cx = arc["center"][0].get<double>();
        double cy = arc["center"][1].get<double>();
        double r = arc.value("radius", 0.0);
        if (r <= 0.0) continue;
        hit(cx + r, cy);
        hit(cx - r, cy);
        hit(cx, cy + r);
        hit(cx, cy - r);
    }
    if (any) bbox = json::array({minx, miny, maxx, maxy});
}

// Takes the lines and lets each one go once it is written: the JSON is six times as large, and
// the lines of an assembly run to tens of megabytes.
json polylines_to_json(std::vector<std::vector<std::array<double, 2>>> pls) {
    json arr = json::array();
    arr.get_ref<json::array_t&>().reserve(pls.size());
    for (auto& pl : pls) {
        json j = json::array();
        j.get_ref<json::array_t&>().reserve(pl.size());
        for (const auto& p : pl) j.push_back(json::array({p[0], p[1]}));
        arr.push_back(std::move(j));
        pl = {};
    }
    return arr;
}

// R4 — polygonal HLR fallback for purely-curved (revolved/lofted) solids. The exact
// HLRBRep_Algo can return ZERO edges for a body whose visible outline is entirely a
// surface silhouette (no sharp edges) — e.g. a sphere or a smooth solid of revolution —
// because its outline computation on exact curved geometry is fragile and occasionally
// yields an empty result. HLRBRep_PolyAlgo runs the same hidden-line removal on each
// shape's TRIANGULATION, which robustly produces the silhouette outline as polyline
// edges. We mesh each shape first (BRepMesh) then project. The outline comes back as line
// edges (polyline-approximated silhouette) with no analytic circles and no HLR data edge to
// trace — that is acceptable: the round silhouette still draws, and the common faceted
// path keeps using the exact algo (sharper, analytic arcs, provenance). Appends into
// `visible`/`hidden`; never throws (a failed poly pass just adds nothing).
void poly_hlr_fallback(const std::vector<TopoDS_Shape>& shapes, const gp_Ax2& ax, double scale,
                       std::array<double, 2> position, double lin_defl, double ang_defl,
                       bool show_hidden,
                       std::vector<std::vector<std::array<double, 2>>>& visible,
                       std::vector<std::vector<std::array<double, 2>>>& hidden) {
    try {
        HLRAlgo_Projector projector(ax);
        Handle(HLRBRep_PolyAlgo) algo = new HLRBRep_PolyAlgo();
        bool any = false;
        for (const auto& sh : shapes) {
            if (sh.IsNull()) continue;
            // A reasonably fine mesh so the silhouette reads smooth at common scales, on a
            // private copy: the bodies belong to the document (and to any open assembly
            // that shares them), and re-meshing them in place raced those readers.
            TopoDS_Shape meshed = sh;
            try {
                meshed = BRepBuilderAPI_Copy(sh, Standard_False, Standard_True).Shape();
                BRepMesh_IncrementalMesh mesher(meshed, 0.1, Standard_False, 0.35, Standard_True);
                if (!mesher.IsDone() || (mesher.GetStatusFlags() & IMeshData_Failure)) mesher.Perform();
            } catch (...) { /* fall through — Load anyway, it may already be meshed */ }
            algo->Load(meshed);
            any = true;
        }
        if (!any) return;
        algo->Projector(projector);
        algo->Update();
        HLRBRep_PolyHLRToShape hlr;
        hlr.Update(algo);
        compound_polylines(hlr.VCompound(), scale, position, lin_defl, ang_defl, visible);
        compound_polylines(hlr.OutLineVCompound(), scale, position, lin_defl, ang_defl, visible);
        if (show_hidden) {
            compound_polylines(hlr.HCompound(), scale, position, lin_defl, ang_defl, hidden);
            compound_polylines(hlr.OutLineHCompound(), scale, position, lin_defl, ang_defl, hidden);
        }
    } catch (...) { /* poly fallback failed -> leave visible/hidden as the exact pass left them */ }
}

// The polygonal fallback's lines have no HLR data edge to trace, so they carry null sources.
void pad_sources(HlrLayers& layers) {
    while (layers.visible_src.size() < layers.visible.size()) layers.visible_src.push_back(nullptr);
    while (layers.hidden_src.size() < layers.hidden.size()) layers.hidden_src.push_back(nullptr);
}

}  // namespace

std::vector<SourceTopology> index_source_topology(const std::vector<TopoDS_Shape>& shapes) {
    std::vector<SourceTopology> out(shapes.size());
    chudware::pool::shared().parallel_for(static_cast<int>(shapes.size()), [&](int b) {
        const TopoDS_Shape& body = shapes[b];
        if (body.IsNull()) return;
        SourceTopology& t = out[b];
        // Contained per body: a body whose topology cannot be indexed still projects, and its
        // lines keep body + edge ids with null sids rather than failing the whole drawing.
        try {
            // An unfiltered query lists every face / edge in TopExp::MapShapes order, so the
            // i-th selector IS id i + 1 — and its sid is byte-for-byte the one doc_query hands
            // out for that entity (same resolver, same fingerprint).
            const QueryPicks faces = resolve_geom_query(body, json{{"of", "face"}});
            const QueryPicks edges = resolve_geom_query(body, json{{"of", "edge"}});
            for (const json& m : faces.selectors) t.face_sids.push_back(m.value("sid", std::string()));
            for (const json& m : edges.selectors) t.edge_sids.push_back(m.value("sid", std::string()));
            TopTools_IndexedMapOfShape fmap, emap;
            TopExp::MapShapes(body, TopAbs_FACE, fmap);
            TopExp::MapShapes(body, TopAbs_EDGE, emap);
            TopTools_IndexedDataMapOfShapeListOfShape edge_faces;
            TopExp::MapShapesAndAncestors(body, TopAbs_EDGE, TopAbs_FACE, edge_faces);
            t.edge_faces.resize(static_cast<std::size_t>(emap.Extent()));
            for (int e = 1; e <= emap.Extent(); ++e) {
                const int k = edge_faces.FindIndex(emap(e));
                if (k == 0) continue;
                std::vector<int>& ids = t.edge_faces[static_cast<std::size_t>(e - 1)];
                for (TopTools_ListIteratorOfListOfShape it(edge_faces(k)); it.More(); it.Next()) {
                    const int f = fmap.FindIndex(it.Value());
                    if (f != 0 && std::find(ids.begin(), ids.end(), f) == ids.end()) ids.push_back(f);
                }
            }
        } catch (...) {
            t = SourceTopology{};
        }
    });
    return out;
}

json project_view(const std::vector<TopoDS_Shape>& shapes,
                  const std::string& orientation, double scale,
                  std::array<double, 2> position, bool show_hidden,
                  const std::string& view_id,
                  const std::vector<SourceTopology>* topology,
                  const ViewLines* lines) {
    json base = {{"view_id", view_id}, {"scale", scale},
                 {"orientation", orientation}, {"visible", json::array()},
                 {"hidden", json::array()}, {"visible_src", json::array()},
                 {"hidden_src", json::array()}, {"arcs", json::array()},
                 {"bbox", json(nullptr)}, {"ms", 0.0}, {"error", json(nullptr)}};
    if (shapes.empty()) {
        base["error"] = "source has no bodies to project";
        return base;
    }
    try {
        Vec3 view_dir, screen_x;
        if (!orient_axes(orientation, view_dir, screen_x)) {
            base["error"] = "unknown orientation '" + orientation + "'";
            return base;
        }
        const gp_Ax2 ax = hlr_frame(view_dir, screen_x);

        const double lin_defl = 0.05, ang_defl = 0.35;
        HlrLayers layers;
        ViewLines own;
        if (!lines) {
            LoadedView hlr = load_outlines(search_outlines(shapes, ax));
            own = finish_view(hlr, false, traces_of(shapes));
            lines = &own;
        }
        draw_lines(*lines, topology, scale, position, lin_defl, ang_defl, show_hidden, layers);
        std::vector<std::vector<std::array<double, 2>>>& visible = layers.visible;
        std::vector<std::vector<std::array<double, 2>>>& hidden = layers.hidden;

        // R4 — a purely-curved solid (revolve/loft, e.g. a sphere or smooth body of
        // revolution) can yield ZERO edges from the exact HLR (its outline is a surface
        // silhouette the exact algo failed to emit). Retry on the triangulated mesh, which
        // robustly produces the silhouette outline as polylines, so revolved parts project
        // into proper views instead of an empty drawing.
        if (visible.empty() && hidden.empty())
            poly_hlr_fallback(shapes, ax, scale, position, lin_defl, ang_defl, show_hidden,
                              visible, hidden);
        pad_sources(layers);

        json bbox = bbox_of(visible, hidden);
        // Use the exact arc extents (not the tessellated polyline points) so round-face
        // dimensions come out clean — e.g. a cylinder height reads 80, not 79.90 (D6).
        expand_bbox_with_arcs(bbox, layers.arcs);
        base["bbox"] = std::move(bbox);
        base["visible"] = polylines_to_json(std::move(visible));
        base["hidden"] = polylines_to_json(std::move(hidden));
        base["visible_src"] = std::move(layers.visible_src);
        base["hidden_src"] = std::move(layers.hidden_src);
        base["arcs"] = std::move(layers.arcs);
    } catch (const std::exception& exc) {
        base["error"] = std::string("exception: ") + exc.what();
    } catch (...) {
        base["error"] = "unknown HLR exception";
    }
    return base;
}

std::vector<std::shared_ptr<const ViewLines>> hide_lines(
    const std::vector<TopoDS_Shape>& shapes, const std::vector<std::string>& orientations) {
    // The outlines that can share the pool come first, for every view. Then each view is finished
    // on a worker while the rest of the next one's outlines are searched here, a view at an angle
    // first: most bodies overlap in it, so it takes longest. The tasks own what they use, so one
    // that outlives a fault on this thread stays harmless.
    struct Work {
        std::vector<LoadedView> hlr;
        std::vector<BodyTrace> traces;
        std::vector<std::shared_ptr<const ViewLines>> out;
    };
    const auto work = std::make_shared<Work>();
    work->hlr.resize(orientations.size());
    work->out.resize(orientations.size());
    work->traces = traces_of(shapes);
    std::vector<std::pair<std::size_t, gp_Ax2>> views;
    for (std::size_t i = 0; i < orientations.size(); ++i) {
        Vec3 view_dir, screen_x;
        if (!orient_axes(orientations[i], view_dir, screen_x)) continue;
        const bool square = std::count(view_dir.begin(), view_dir.end(), 0.0) == 2;
        views.emplace(square ? views.end() : views.begin(), i, hlr_frame(view_dir, screen_x));
    }
    std::vector<OutlineSearch> searches(orientations.size());
    for (auto view = views.begin(); view != views.end();) {
        try {
            searches[view->first] = search_outlines(shapes, view->second);
            ++view;
        } catch (...) { view = views.erase(view); /* left out; project_view reports it */ }
    }
    std::vector<std::future<void>> tasks;
    for (const auto& [i, ax] : views) {
        bool updated = false;
        try {
            work->hlr[i] = load_outlines(std::move(searches[i]));
            if (!work->hlr[i].outlined) {  // searches contours again, so not beside this loop
                work->hlr[i].update();
                updated = true;
            }
        } catch (...) { continue; /* left out; project_view reports it */ }
        tasks.push_back(chudware::pool::shared().submit([work, i = i, updated] {
            work->out[i] = std::make_shared<const ViewLines>(finish_view(
                work->hlr[i], updated, work->traces));
            work->hlr[i] = LoadedView{};
        }));
    }
    for (std::future<void>& task : tasks) {
        try {
            task.get();
        } catch (...) { /* left out; project_view reports it */ }
    }
    return work->out;
}

namespace {

// A half-space box: the region on the +normal side of the plane through `point`, extending
// `depth` along +normal (depth<=0 -> BIG, a true half-space). Returned as a TopoDS box tool.
TopoDS_Shape half_space_box(Vec3 normal, Vec3 point, double depth) {
    Vec3 n = normalize(normal);
    const double BIG = 100000.0;
    double dz = (depth > 0.0) ? depth : BIG;
    Vec3 seed = {1, 0, 0};
    if (std::fabs(dot(seed, n)) > 0.9) seed = {0, 1, 0};
    Vec3 u = normalize(cross(n, seed));
    Vec3 nu = cross(n, u);
    Vec3 origin = {point[0] - u[0] * BIG - nu[0] * BIG,
                   point[1] - u[1] * BIG - nu[1] * BIG,
                   point[2] - u[2] * BIG - nu[2] * BIG};
    gp_Ax2 ax(gp_Pnt(origin[0], origin[1], origin[2]),
              gp_Dir(n[0], n[1], n[2]), gp_Dir(u[0], u[1], u[2]));
    return BRepPrimAPI_MakeBox(ax, 2 * BIG, 2 * BIG, dz).Shape();
}

// Cut raw_shape by the +normal half-space through point. Mirrors _half_space_cut.
TopoDS_Shape half_space_cut(const TopoDS_Shape& raw, Vec3 normal, Vec3 point) {
    TopoDS_Shape tool = half_space_box(normal, point, 0.0);
    BRepAlgoAPI_Cut cut(raw, tool);
    if (!cut.IsDone()) throw std::runtime_error("section half-space cut failed");
    return cut.Shape();
}

// Section cut for a view: removes the +normal side of the plane (mode "full"), and for a
// HALF section removes only the half on the +half_axis side (intersection of the two
// half-spaces) so the other half stays an unsectioned external view. `depth` (>0) limits
// how deep behind the plane is removed. Returns the cut body; `trace` receives the cut's
// history (rebuilt edge/face -> the raw edge/face it replaces, and each new cut-plane edge ->
// the raw face it was cut from) so the section's lines keep their model identity.
TopoDS_Shape section_cut(const TopoDS_Shape& raw, Vec3 normal, Vec3 point, const std::string& mode,
                         double depth, const Vec3* half_axis, BodyTrace& trace) {
    // A body clear of the plane needs no cut: it stays whole, or goes whole.
    Bnd_Box box;
    BRepBndLib::Add(raw, box, Standard_False);
    if (!box.IsVoid() && !box.IsOpen()) {
        double x0, y0, z0, x1, y1, z1;
        box.Get(x0, y0, z0, x1, y1, z1);
        const Vec3 middle = {(x0 + x1) / 2 - point[0], (y0 + y1) / 2 - point[1],
                             (z0 + z1) / 2 - point[2]};
        const double at = dot(middle, normal), clear = 1e-3;
        const double reach = (x1 - x0) / 2 * std::fabs(normal[0]) +
                             (y1 - y0) / 2 * std::fabs(normal[1]) +
                             (z1 - z0) / 2 * std::fabs(normal[2]);
        if (at + reach < -clear) return raw;
        if (mode != "half" && depth <= 0.0 && at - reach > clear &&
            std::sqrt(dot(middle, middle)) < 1e4) {
            TopoDS_Compound nothing;
            BRep_Builder().MakeCompound(nothing);
            return nothing;
        }
    }
    TopoDS_Shape tool = half_space_box(normal, point, depth);
    if (mode == "half" && half_axis && std::sqrt(dot(*half_axis, *half_axis)) > 1e-9) {
        TopoDS_Shape side = half_space_box(*half_axis, point, 0.0);
        BRepAlgoAPI_Common common(tool, side);
        if (common.IsDone()) tool = common.Shape();
    }
    TopTools_ListOfShape body, tools;
    body.Append(raw);
    tools.Append(tool);
    BRepAlgoAPI_Cut cut;
    cut.SetArguments(body);
    cut.SetTools(tools);
    cut.SetNonDestructive(Standard_True);  // the body is the document's, and other threads read it
    cut.Build();
    if (!cut.IsDone()) throw std::runtime_error("section cut failed");
    for (TopAbs_ShapeEnum kind : {TopAbs_EDGE, TopAbs_FACE}) {
        TopTools_IndexedMapOfShape subs;
        TopExp::MapShapes(raw, kind, subs);
        for (int i = 1; i <= subs.Extent(); ++i) {
            for (TopTools_ListIteratorOfListOfShape it(cut.Modified(subs(i))); it.More(); it.Next())
                trace.origin.Bind(it.Value(), subs(i));
            if (kind != TopAbs_FACE) continue;
            for (TopTools_ListIteratorOfListOfShape it(cut.Generated(subs(i))); it.More(); it.Next())
                if (it.Value().ShapeType() == TopAbs_EDGE) trace.cut_face.Bind(it.Value(), subs(i));
        }
    }
    return cut.Shape();
}

using SectionPoint = std::array<double, 2>;
using SectionPolygon = std::vector<SectionPoint>;

// Traverse the oriented edges in their wire order. Curve parameter order alone does not
// follow a reversed edge, and TopExp_Explorer does not promise connected edge order.
SectionPolygon section_wire_polygon(const TopoDS_Wire& wire, const TopoDS_Face& face,
                                    Vec3 sx, Vec3 sy, double scale,
                                    std::array<double, 2> position) {
    SectionPolygon poly;
    // Edges made by the section's boolean cut meet within their vertex tolerance, not
    // exactly, so a curved edge's last sample can miss the next edge's start by that much.
    double gap = 1e-6;
    for (TopExp_Explorer exp(wire, TopAbs_VERTEX); exp.More(); exp.Next())
        gap = std::max(gap, 2.0 * BRep_Tool::Tolerance(TopoDS::Vertex(exp.Current())));
    const double tolerance = gap * std::max(1.0, std::fabs(scale));
    auto same = [&](const SectionPoint& a, const SectionPoint& b) {
        return std::hypot(a[0] - b[0], a[1] - b[1]) <= tolerance;
    };
    std::size_t edge_count = 0;
    for (BRepTools_WireExplorer exp(wire, face); exp.More(); exp.Next()) {
        const TopoDS_Edge& edge = exp.Current();
        if (BRep_Tool::Degenerated(edge)) continue;
        ++edge_count;
        BRepAdaptor_Curve ad(edge);
        const bool reversed = edge.Orientation() == TopAbs_REVERSED;
        auto append = [&](const gp_Pnt& q, bool first) {
            Vec3 v = {q.X(), q.Y(), q.Z()};
            SectionPoint p = {dot(v, sx) * scale + position[0],
                              dot(v, sy) * scale + position[1]};
            if (first && !poly.empty() && !same(poly.back(), p))
                throw std::runtime_error("section wire edges are not connected");
            if (poly.empty() || !same(poly.back(), p)) poly.push_back(p);
        };
        if (ad.GetType() == GeomAbs_Line) {
            append(ad.Value(reversed ? ad.LastParameter() : ad.FirstParameter()), true);
            append(ad.Value(reversed ? ad.FirstParameter() : ad.LastParameter()), false);
        } else {
            std::vector<gp_Pnt> samples;
            try {
                const double s = std::max(std::fabs(scale), 1e-6);
                GCPnts_TangentialDeflection disc(ad, 0.3, 0.05 / s);
                for (int k = 1; k <= disc.NbPoints(); ++k) samples.push_back(disc.Value(k));
            } catch (...) {
                throw std::runtime_error("section curved wire sampling failed");
            }
            if (samples.size() < 2) throw std::runtime_error("section curved wire sampling failed");
            if (reversed) std::reverse(samples.begin(), samples.end());
            for (std::size_t k = 0; k < samples.size(); ++k) append(samples[k], k == 0);
        }
    }
    std::size_t expected_edges = 0;
    for (TopExp_Explorer exp(wire, TopAbs_EDGE); exp.More(); exp.Next())
        if (!BRep_Tool::Degenerated(TopoDS::Edge(exp.Current()))) ++expected_edges;
    if (edge_count != expected_edges)
        throw std::runtime_error("section wire traversal omitted edges");
    if (poly.size() < 4 || !same(poly.front(), poly.back()))
        throw std::runtime_error("section wire is not a closed polygon");
    poly.pop_back();  // cyclic vertices; closed explicitly after holes are joined
    return poly;
}

double section_polygon_area(const SectionPolygon& poly) {
    double twice_area = 0.0;
    const SectionPoint origin = poly.front();
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const auto& a = poly[i];
        const auto& b = poly[(i + 1) % poly.size()];
        twice_area += (a[0] - origin[0]) * (b[1] - origin[1]) -
                      (b[0] - origin[0]) * (a[1] - origin[1]);
    }
    return twice_area;
}

// section_faces is a public list of polygons. Encode a face with holes as a single
// closed polygon by traversing a zero-width bridge to each oppositely wound inner
// wire and back. Both even-odd and nonzero winding leave the holes empty. A ray
// from each hole's rightmost vertex connects to the nearest already joined contour;
// visiting holes right-to-left prevents the ray crossing an unjoined hole.
SectionPolygon section_polygon_with_holes(SectionPolygon outer,
                                          std::vector<SectionPolygon> holes) {
    auto rightmost = [](const SectionPolygon& ring) {
        return std::max_element(ring.begin(), ring.end(), [](const auto& a, const auto& b) {
            return a[0] < b[0] || (a[0] == b[0] && a[1] > b[1]);
        });
    };
    std::sort(holes.begin(), holes.end(), [&](const auto& a, const auto& b) {
        return (*rightmost(a))[0] > (*rightmost(b))[0];
    });
    const double outer_area = section_polygon_area(outer);
    for (SectionPolygon& hole : holes) {
        if ((section_polygon_area(hole) > 0.0) == (outer_area > 0.0))
            std::reverse(hole.begin(), hole.end());
        const std::size_t h = static_cast<std::size_t>(rightmost(hole) - hole.begin());
        const SectionPoint hp = hole[h];
        std::size_t edge = outer.size();
        double nearest_x = 0.0;
        for (std::size_t i = 0; i < outer.size(); ++i) {
            const SectionPoint& a = outer[i];
            const SectionPoint& b = outer[(i + 1) % outer.size()];
            if (!((a[1] <= hp[1] && hp[1] < b[1]) ||
                  (b[1] <= hp[1] && hp[1] < a[1])))
                continue;
            const double x = a[0] + (hp[1] - a[1]) * (b[0] - a[0]) / (b[1] - a[1]);
            if (x > hp[0] && (edge == outer.size() || x < nearest_x)) {
                edge = i;
                nearest_x = x;
            }
        }
        if (edge == outer.size())
            throw std::runtime_error("section hole cannot be joined to its outer wire");
        const SectionPoint bridge = {nearest_x, hp[1]};
        SectionPolygon joined;
        joined.reserve(outer.size() + hole.size() + 3);
        joined.insert(joined.end(), outer.begin(), outer.begin() + edge + 1);
        joined.push_back(bridge);
        for (std::size_t k = 0; k <= hole.size(); ++k)
            joined.push_back(hole[(h + k) % hole.size()]);
        joined.push_back(bridge);
        joined.insert(joined.end(), outer.begin() + edge + 1, outer.end());
        outer = std::move(joined);
    }
    outer.push_back(outer.front());
    return outer;
}

// Project each real cut-plane face, retaining all of its ordered boundary wires.
void section_face_polygons(const TopoDS_Shape& cut_shape, Vec3 normal, Vec3 point,
                           Vec3 sx, Vec3 sy, double scale,
                           std::array<double, 2> position,
                           std::vector<std::vector<std::array<double, 2>>>& polys) {
    Vec3 n = normalize(normal);
    TopTools_IndexedMapOfShape fmap;
    TopExp::MapShapes(cut_shape, TopAbs_FACE, fmap);
    for (int i = 1; i <= fmap.Extent(); ++i) {
        TopoDS_Face f = TopoDS::Face(fmap.FindKey(i).Oriented(TopAbs_FORWARD));
        BRepAdaptor_Surface surf(f);
        if (surf.GetType() != GeomAbs_Plane) continue;
        gp_Dir fn = surf.Plane().Axis().Direction();
        Vec3 fnv = {fn.X(), fn.Y(), fn.Z()};
        if (std::fabs(std::fabs(dot(fnv, n)) - 1.0) > 1e-6) continue;
        GProp_GProps g;
        BRepGProp::SurfaceProperties(f, g);
        gp_Pnt c = g.CentreOfMass();
        Vec3 cvec = {c.X(), c.Y(), c.Z()};
        Vec3 cp = {cvec[0] - point[0], cvec[1] - point[1], cvec[2] - point[2]};
        if (std::fabs(dot(cp, n)) > 1e-6) continue;
        const TopoDS_Wire outer = BRepTools::OuterWire(f);
        if (outer.IsNull()) throw std::runtime_error("section face has no outer wire");
        SectionPolygon poly = section_wire_polygon(outer, f, sx, sy, scale, position);
        std::vector<SectionPolygon> holes;
        for (TopExp_Explorer exp(f, TopAbs_WIRE); exp.More(); exp.Next()) {
            const TopoDS_Wire wire = TopoDS::Wire(exp.Current());
            if (!wire.IsSame(outer))
                holes.push_back(section_wire_polygon(wire, f, sx, sy, scale, position));
        }
        polys.push_back(section_polygon_with_holes(std::move(poly), std::move(holes)));
    }
}

}  // namespace

struct SectionCut {
    Vec3 normal, point, half_axis;     // the plane it was cut at
    std::vector<TopoDS_Shape> bodies;  // cut, one for each source body
    ViewLines lines;
};

json project_section(const std::vector<TopoDS_Shape>& shapes, const json& plane,
                     double scale, std::array<double, 2> position, bool show_hidden,
                     const std::string& view_id,
                     const std::vector<SourceTopology>* topology,
                     std::shared_ptr<const SectionCut>* kept) {
    json base = {{"view_id", view_id}, {"scale", scale}, {"orientation", "section"},
                 {"visible", json::array()}, {"hidden", json::array()},
                 {"visible_src", json::array()}, {"hidden_src", json::array()},
                 {"section_faces", json::array()}, {"arcs", json::array()},
                 {"bbox", json(nullptr)}, {"ms", 0.0}, {"error", json(nullptr)}};
    if (shapes.empty()) {
        base["error"] = "source has no bodies to project";
        return base;
    }
    // Resolve the explicit world plane {normal, point} (cut_line form deferred).
    if (!plane.is_object() || !plane.contains("normal") || !plane.contains("point"))
        throw std::runtime_error("section needs a world 'plane' {normal, point}");
    Vec3 normal = {plane["normal"][0], plane["normal"][1], plane["normal"][2]};
    Vec3 point = {plane["point"][0], plane["point"][1], plane["point"][2]};
    if (std::sqrt(dot(normal, normal)) < 1e-9)
        throw std::runtime_error("section plane.normal must be nonzero");
    normal = normalize(normal);
    // Custom-section controls (optional): mode (full|half), depth clip, reverse side, and
    // the in-plane half_axis along which a half section keeps the unsectioned half.
    std::string mode = plane.value("mode", std::string("full"));
    double depth = plane.value("depth", 0.0);
    if (plane.value("reverse", false)) normal = {-normal[0], -normal[1], -normal[2]};
    Vec3 half_axis{0, 0, 0};
    bool have_half = false;
    if (plane.contains("half_axis") && plane["half_axis"].is_array() &&
        plane["half_axis"].size() == 3) {
        half_axis = {plane["half_axis"][0], plane["half_axis"][1], plane["half_axis"][2]};
        have_half = std::sqrt(dot(half_axis, half_axis)) > 1e-9;
    }
    std::shared_ptr<const SectionCut> cut = kept ? *kept : nullptr;
    // The plane asked for can differ from the kept cut's by a rounding error, enough to put the
    // edge of a half section beside the bodies' own: draw everything at the cut's.
    if (cut) {
        normal = cut->normal;
        point = cut->point;
        half_axis = cut->half_axis;
    }
    // The cut removes the +normal half and the eye sits on that removed side, looking back
    // at the cut face: the line of sight is -normal.
    const Vec3 view_dir = {-normal[0], -normal[1], -normal[2]};
    // screen_x: a world axis most perpendicular to the plane normal.
    Vec3 seed = {0, 0, 1};
    if (std::fabs(dot(seed, normal)) > 0.9) seed = {1, 0, 0};
    Vec3 sx = normalize(cross(seed, normal));

    try {
        // Re-orthogonalize sx against the normal.
        double sl = dot(sx, normal);
        sx = {sx[0] - normal[0] * sl, sx[1] - normal[1] * sl, sx[2] - normal[2] * sl};
        if (std::sqrt(dot(sx, sx)) < 1e-9) {
            Vec3 sd = {0, 0, 1};
            if (std::fabs(dot(sd, normal)) > 0.9) sd = {1, 0, 0};
            sx = cross(sd, normal);
        }
        sx = normalize(sx);
        Vec3 sy = normalize(cross(sx, view_dir));
        base["sheet_axes"] = {sx, sy};

        const gp_Ax2 ax = hlr_frame(view_dir, sx);
        const int count = static_cast<int>(shapes.size());
        if (!cut) {
            const auto made = std::make_shared<SectionCut>();
            made->normal = normal;
            made->point = point;
            made->half_axis = half_axis;
            std::vector<BodyTrace> traces(shapes.size());
            made->bodies.resize(shapes.size());
            chudware::pool::shared().parallel_for(count, [&](int i) {
                fill_trace(traces[i], shapes[i], i + 1);
                try {
                    made->bodies[i] = section_cut(shapes[i], normal, point, mode, depth,
                                                  have_half ? &half_axis : nullptr, traces[i]);
                } catch (...) {
                    traces[i].origin.Clear();
                    traces[i].cut_face.Clear();
                    made->bodies[i] = shapes[i];
                }
            });
            LoadedView hlr = load_outlines(search_outlines(made->bodies, ax));
            made->lines = finish_view(hlr, false, traces);
            cut = made;
            if (kept) *kept = cut;
        }

        std::vector<std::vector<SectionPolygon>> faces_of(shapes.size());
        std::vector<std::exception_ptr> failed(shapes.size());
        chudware::pool::shared().parallel_for(count, [&](int i) {
            try {
                section_face_polygons(cut->bodies[i], normal, point, sx, sy, scale, position,
                                      faces_of[i]);
            } catch (...) {
                failed[i] = std::current_exception();
            }
        });
        for (const std::exception_ptr& fault : failed)
            if (fault) std::rethrow_exception(fault);
        std::vector<SectionPolygon> section_faces;
        json section_bodies = json::array();
        for (std::size_t body_index = 0; body_index < shapes.size(); ++body_index) {
            const std::vector<SectionPolygon>& body_faces = faces_of[body_index];
            section_faces.insert(section_faces.end(), body_faces.begin(), body_faces.end());
            json body = {{"body_index", body_index},
                         {"faces", polylines_to_json(body_faces)}};
            if (plane.contains("hatch_styles") && plane["hatch_styles"].is_array() &&
                body_index < plane["hatch_styles"].size() &&
                plane["hatch_styles"][body_index].is_object())
                body["hatch_style"] = plane["hatch_styles"][body_index];
            else if (plane.contains("hatch_style") && plane["hatch_style"].is_object())
                body["hatch_style"] = plane["hatch_style"];
            else
                body["hatch_style"] = json{{"pattern", "single"},
                                            {"angle_deg", 45.0 + 90.0 * (body_index % 2)},
                                            {"spacing_mm", 3.0}};
            section_bodies.push_back(std::move(body));
        }

        const double lin_defl = 0.05, ang_defl = 0.35;
        HlrLayers layers;
        draw_lines(cut->lines, topology, scale, position, lin_defl, ang_defl, show_hidden, layers);
        std::vector<std::vector<std::array<double, 2>>>& visible = layers.visible;
        std::vector<std::vector<std::array<double, 2>>>& hidden = layers.hidden;

        // R4 — section of a purely-curved solid: if the exact HLR produced no edges, retry
        // the cut bodies through the polygonal (triangulated) HLR so a revolved part still
        // shows its outline in the section view.
        if (visible.empty() && hidden.empty())
            poly_hlr_fallback(cut->bodies, ax, scale, position, lin_defl, ang_defl, show_hidden,
                              visible, hidden);
        pad_sources(layers);

        // HALF section: draw the division boundary line where the sectioned half meets the
        // unsectioned external half, so it no longer reads as a full section. The division
        // plane has normal `half_axis` through `point`; projected into the (sx,sy) screen it
        // is the line through the projected `point`, running PERPENDICULAR to the projected
        // half_axis. We clip it to the geometry bbox so it reaches both edges of the part. (D11)
        std::vector<std::vector<std::array<double, 2>>> all = visible;
        all.insert(all.end(), hidden.begin(), hidden.end());
        all.insert(all.end(), section_faces.begin(), section_faces.end());
        json bbox = bbox_of(all, {});
        expand_bbox_with_arcs(bbox, layers.arcs);
        if (mode == "half" && have_half && bbox.is_array() && bbox.size() == 4) {
            // Projected division point + half_axis direction in sheet (scaled) coordinates.
            double bdx = dot(half_axis, sx), bdy = dot(half_axis, sy);
            double blen = std::sqrt(bdx * bdx + bdy * bdy);
            double minx = bbox[0].get<double>(), miny = bbox[1].get<double>();
            double maxx = bbox[2].get<double>(), maxy = bbox[3].get<double>();
            if (blen > 1e-9 && maxx > minx && maxy > miny) {
                // Boundary runs perpendicular to the projected half_axis through the cut point.
                double dirx = -bdy / blen, diry = bdx / blen;
                double cx = dot(point, sx) * scale + position[0];
                double cy = dot(point, sy) * scale + position[1];
                // Clip the infinite division line to the bbox rectangle (Liang–Barsky) so it
                // spans the part without overshooting / re-inflating the view bounds.
                double t0 = -1e30, t1 = 1e30;
                const double pq[4][2] = {{-dirx, cx - minx}, {dirx, maxx - cx},
                                         {-diry, cy - miny}, {diry, maxy - cy}};
                bool ok = true;
                for (auto& e : pq) {
                    double p = e[0], q = e[1];
                    if (std::fabs(p) < 1e-12) { if (q < 0) { ok = false; break; } continue; }
                    double t = q / p;
                    if (p < 0) t0 = std::max(t0, t); else t1 = std::min(t1, t);
                }
                if (ok && t1 > t0) {
                    std::vector<std::array<double, 2>> boundary = {
                        {cx + dirx * t0, cy + diry * t0},
                        {cx + dirx * t1, cy + diry * t1}};
                    visible.push_back(boundary);
                    layers.visible_src.push_back(nullptr);
                }
            }
        }

        base["visible"] = polylines_to_json(std::move(visible));
        base["hidden"] = polylines_to_json(std::move(hidden));
        base["visible_src"] = std::move(layers.visible_src);
        base["hidden_src"] = std::move(layers.hidden_src);
        base["arcs"] = std::move(layers.arcs);
        base["section_faces"] = polylines_to_json(section_faces);
        base["section_bodies"] = section_bodies;
        base["bbox"] = bbox;
        if (section_faces.empty()) base["error"] = "cut plane does not intersect the model";
    } catch (const std::exception& exc) {
        base["error"] = std::string("exception: ") + exc.what();
    } catch (...) {
        base["error"] = "unknown section exception";
    }
    return base;
}

namespace {

// Clip a sheet polyline to the disc; mirrors _clip_polyline_to_circle.
std::vector<std::vector<std::array<double, 2>>> clip_to_circle(
    const std::vector<std::array<double, 2>>& pl, double cx, double cy, double r) {
    double r2 = r * r;
    auto inside = [&](const std::array<double, 2>& p) {
        return (p[0] - cx) * (p[0] - cx) + (p[1] - cy) * (p[1] - cy) <= r2;
    };
    auto intersect = [&](const std::array<double, 2>& p0,
                         const std::array<double, 2>& p1, double& t) -> bool {
        double dx = p1[0] - p0[0], dy = p1[1] - p0[1];
        double fx = p0[0] - cx, fy = p0[1] - cy;
        double a = dx * dx + dy * dy;
        if (a < 1e-12) return false;
        double b = 2 * (fx * dx + fy * dy);
        double c = fx * fx + fy * fy - r2;
        double disc = b * b - 4 * a * c;
        if (disc < 0) return false;
        double sq = std::sqrt(disc);
        double t0 = (-b - sq) / (2 * a), t1 = (-b + sq) / (2 * a);
        bool ok = false;
        double best = 2.0;
        for (double tt : {t0, t1})
            if (tt >= 0.0 && tt <= 1.0 && tt < best) {
                best = tt;
                ok = true;
            }
        if (ok) t = best;
        return ok;
    };
    std::vector<std::vector<std::array<double, 2>>> out;
    std::vector<std::array<double, 2>> cur;
    for (std::size_t i = 0; i < pl.size(); ++i) {
        const auto& pt = pl[i];
        if (inside(pt)) {
            if (cur.empty() && i > 0) {
                double t;
                if (intersect(pl[i - 1], pt, t))
                    cur.push_back({pl[i - 1][0] + t * (pt[0] - pl[i - 1][0]),
                                   pl[i - 1][1] + t * (pt[1] - pl[i - 1][1])});
            }
            cur.push_back(pt);
        } else {
            if (!cur.empty()) {
                double t;
                if (intersect(pl[i - 1], pt, t))
                    cur.push_back({pl[i - 1][0] + t * (pt[0] - pl[i - 1][0]),
                                   pl[i - 1][1] + t * (pt[1] - pl[i - 1][1])});
                if (cur.size() >= 2) out.push_back(cur);
                cur.clear();
            } else if (i > 0) {
                const auto& p0 = pl[i - 1];
                const auto& p1 = pt;
                double dx = p1[0] - p0[0], dy = p1[1] - p0[1];
                double fx = p0[0] - cx, fy = p0[1] - cy;
                double a = dx * dx + dy * dy;
                if (a >= 1e-12) {
                    double b = 2 * (fx * dx + fy * dy);
                    double cc = fx * fx + fy * fy - r2;
                    double dsc = b * b - 4 * a * cc;
                    if (dsc > 0) {
                        double sq = std::sqrt(dsc);
                        double t0 = (-b - sq) / (2 * a), t1 = (-b + sq) / (2 * a);
                        if (t0 >= 0.0 && t0 <= 1.0 && t1 >= 0.0 && t1 <= 1.0 && t1 > t0)
                            out.push_back({{p0[0] + t0 * dx, p0[1] + t0 * dy},
                                           {p0[0] + t1 * dx, p0[1] + t1 * dy}});
                    }
                }
            }
        }
    }
    if (cur.size() >= 2) out.push_back(cur);
    return out;
}

bool is_xy_pair(const json& p) {
    return p.is_array() && p.size() == 2 && p[0].is_number() && p[1].is_number();
}

}  // namespace

json project_detail(const json& parent_geom, std::array<double, 2> center,
                    double radius, double scale, std::array<double, 2> position,
                    const std::string& view_id) {
    json base = {{"view_id", view_id}, {"scale", scale}, {"orientation", "detail"},
                 {"visible", json::array()}, {"hidden", json::array()},
                 {"visible_src", json::array()}, {"hidden_src", json::array()},
                 {"arcs", json::array()}, {"bbox", json(nullptr)}, {"ms", 0.0},
                 {"error", json(nullptr)}};
    double cx = center[0], cy = center[1], r = radius;
    if (r <= 0) {
        base["error"] = "detail radius must be positive";
        return base;
    }
    double parent_scale = parent_geom.value("scale", 1.0);
    if (parent_scale == 0.0) parent_scale = 1.0;
    double mag = scale / parent_scale;
    double px = position[0], py = position[1];
    if (parent_geom.contains("sheet_axes") && is_xy_pair(parent_geom.value("sheet_origin", json()))) {
        base["sheet_axes"] = parent_geom["sheet_axes"];
        base["sheet_origin"] = {(parent_geom["sheet_origin"][0].get<double>() - cx) * mag + px,
                                (parent_geom["sheet_origin"][1].get<double>() - cy) * mag + py};
    }

    try {
        std::vector<std::vector<std::array<double, 2>>> vis_out, hid_out;
        json vis_src = json::array(), hid_src = json::array();
        for (const char* layer : {"visible", "hidden"}) {
            const bool is_visible = std::string(layer) == "visible";
            std::vector<std::vector<std::array<double, 2>>>& kept = is_visible ? vis_out : hid_out;
            json& kept_src = is_visible ? vis_src : hid_src;
            if (!parent_geom.contains(layer) || !parent_geom[layer].is_array()) continue;
            const std::string src_key = std::string(layer) + "_src";
            const json& parent_src =
                parent_geom.contains(src_key) && parent_geom[src_key].is_array()
                    ? parent_geom[src_key] : json::array();
            const json& layer_pls = parent_geom[layer];
            for (std::size_t j = 0; j < layer_pls.size(); ++j) {
                const json& jpl = layer_pls[j];
                const json src = j < parent_src.size() ? parent_src[j] : json(nullptr);
                std::vector<std::array<double, 2>> pl;
                for (const auto& jp : jpl) pl.push_back({jp[0], jp[1]});
                for (auto& sub : clip_to_circle(pl, cx, cy, r)) {
                    if (sub.size() < 2) continue;
                    std::vector<std::array<double, 2>> remapped;
                    for (const auto& p : sub)
                        remapped.push_back({(p[0] - cx) * mag + px, (p[1] - cy) * mag + py});
                    kept.push_back(std::move(remapped));
                    kept_src.push_back(src);
                }
            }
        }
        // Analytic arcs the circle wholly contains, magnified like the polylines. The transform
        // is a uniform scale plus a shift, so each arc keeps its angles and its source edge,
        // and diameter / radius dimensions and hole callouts resolve here as on the parent. An
        // arc the circle cuts through stays drawn by its clipped polyline only.
        json arcs = json::array();
        if (parent_geom.contains("arcs") && parent_geom["arcs"].is_array())
            for (const json& arc : parent_geom["arcs"]) {
                if (!arc.is_object() || !is_xy_pair(arc.value("center", json()))) continue;
                const double ax = arc["center"][0].get<double>(), ay = arc["center"][1].get<double>();
                const double ar = arc.value("radius", 0.0);
                if (!(ar > 0.0) || std::hypot(ax - cx, ay - cy) + ar > r + 1e-9) continue;
                json kept = arc;
                kept["center"] = json::array({(ax - cx) * mag + px, (ay - cy) * mag + py});
                kept["radius"] = ar * mag;
                arcs.push_back(std::move(kept));
            }
        base["visible"] = polylines_to_json(vis_out);
        base["hidden"] = polylines_to_json(hid_out);
        base["visible_src"] = std::move(vis_src);
        base["hidden_src"] = std::move(hid_src);
        json bbox = bbox_of(vis_out, hid_out);
        expand_bbox_with_arcs(bbox, arcs);
        base["bbox"] = std::move(bbox);
        base["arcs"] = std::move(arcs);
        if (vis_out.empty() && hid_out.empty())
            base["error"] = "detail circle encloses no parent geometry";
    } catch (const std::exception& exc) {
        base["error"] = std::string("exception: ") + exc.what();
    } catch (...) {
        base["error"] = "unknown detail exception";
    }
    return base;
}

}  // namespace chudware::doc
