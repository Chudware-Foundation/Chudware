#include "geom/repeated_rims.h"

#include <algorithm>
#include <vector>

#include <BRepAdaptor_Curve.hxx>
#include <BRepTools.hxx>
#include <BRepTools_ReShape.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <NCollection_DataMap.hxx>
#include <ShapeFix_Face.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Pnt.hxx>

namespace geom {
namespace {

// Two edges drawn along one curve between the same vertices.
bool same_line(const TopoDS_Edge& a, const TopoDS_Edge& b) {
    if (a.IsSame(b)) return true;
    if (BRep_Tool::Degenerated(a) || BRep_Tool::Degenerated(b)) return false;
    TopoDS_Vertex a0, a1, b0, b1;
    TopExp::Vertices(a, a0, a1);
    TopExp::Vertices(b, b0, b1);
    if (a0.IsNull() || a1.IsNull() || b0.IsNull() || b1.IsNull()) return false;
    if (!(a0.IsSame(b0) && a1.IsSame(b1)) && !(a0.IsSame(b1) && a1.IsSame(b0))) return false;
    const BRepAdaptor_Curve on_a(a), on_b(b);
    const auto at = [](const BRepAdaptor_Curve& c, double s) {
        return c.Value((1.0 - s) * c.FirstParameter() + s * c.LastParameter());
    };
    const double tolerance = std::max(BRep_Tool::Tolerance(a), BRep_Tool::Tolerance(b));
    const auto along = [&](bool turned) {
        for (const double s : {0.25, 0.5, 0.75})
            if (at(on_a, s).Distance(at(on_b, turned ? 1.0 - s : s)) > tolerance) return false;
        return true;
    };
    return along(false) || along(true);
}

std::vector<TopoDS_Edge> edges_of(const TopoDS_Shape& wire) {
    std::vector<TopoDS_Edge> edges;
    for (TopExp_Explorer ex(wire, TopAbs_EDGE); ex.More(); ex.Next())
        edges.push_back(TopoDS::Edge(ex.Current()));
    return edges;
}

bool same_rim(const std::vector<TopoDS_Edge>& a, const std::vector<TopoDS_Edge>& b) {
    return a.size() == b.size() && std::all_of(a.begin(), a.end(), [&](const TopoDS_Edge& e) {
        return std::any_of(b.begin(), b.end(), [&](const TopoDS_Edge& o) {
            return same_line(e, o);
        });
    });
}

}  // namespace

TopoDS_Shape without_repeated_rims(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return shape;
    const TopoDS_Shape body = shape.Located(TopLoc_Location());
    const Handle(BRepTools_ReShape) edit = new BRepTools_ReShape;
    TopTools_MapOfShape repeated;  // edges
    bool found = false;
    for (TopExp_Explorer faces(body, TopAbs_FACE); faces.More(); faces.Next()) {
        const TopoDS_Face face = TopoDS::Face(faces.Current());
        if (face.NbChildren() < 3) continue;  // an outline and one hole at most
        const TopoDS_Wire outline = BRepTools::OuterWire(face);
        std::vector<std::vector<TopoDS_Edge>> rims;
        std::vector<std::size_t> extra;  // which wires of the face, in order
        std::size_t wire = 0;
        // The rims at each vertex: only those can repeat a rim that has the vertex too.
        NCollection_DataMap<TopoDS_Shape, std::vector<std::size_t>, TopTools_ShapeMapHasher> at;
        for (TopExp_Explorer ex(face, TopAbs_WIRE); ex.More(); ex.Next(), ++wire) {
            const TopExp_Explorer vertex(ex.Current(), TopAbs_VERTEX);
            if (ex.Current().IsSame(outline) || !vertex.More()) continue;
            std::vector<TopoDS_Edge> rim = edges_of(ex.Current());
            const std::vector<std::size_t>* others = at.Seek(vertex.Current());
            const std::vector<TopoDS_Edge>* kept = nullptr;  // the rim that this one repeats
            if (others)
                for (const std::size_t i : *others)
                    if (same_rim(rim, rims[i])) kept = &rims[i];
            if (kept) {
                extra.push_back(wire);
                for (const TopoDS_Edge& edge : rim) {
                    const bool shared = std::any_of(kept->begin(), kept->end(), [&](const TopoDS_Edge& o) {
                        return edge.IsSame(o);
                    });
                    if (!shared && repeated.Add(edge)) edit->Remove(edge);
                }
                continue;
            }
            for (TopExp_Explorer v(ex.Current(), TopAbs_VERTEX); v.More(); v.Next()) {
                if (!at.IsBound(v.Current())) at.Bind(v.Current(), {});
                at.ChangeFind(v.Current()).push_back(rims.size());
            }
            rims.push_back(std::move(rim));
        }
        if (extra.empty()) continue;
        // Built anew, because removing a wire would take both when the face lists one wire twice.
        found = true;
        TopoDS_Shape once = face.EmptyCopied();
        wire = 0;
        for (TopoDS_Iterator child(face); child.More(); child.Next()) {
            const bool is_wire = child.Value().ShapeType() == TopAbs_WIRE;
            if (!is_wire || std::find(extra.begin(), extra.end(), wire) == extra.end())
                BRep_Builder().Add(once, child.Value());
            if (is_wire) ++wire;
        }
        edit->Replace(face, once);
    }
    if (!found) return shape;

    // On the wall of the boss, the curves of the two walks lie a turn apart in the surface's parameters.
    const TopoDS_Shape once = edit->Apply(body);
    const Handle(BRepTools_ReShape) align = new BRepTools_ReShape;
    for (TopExp_Explorer faces(body, TopAbs_FACE); faces.More(); faces.Next()) {
        TopExp_Explorer edge(faces.Current(), TopAbs_EDGE);
        while (edge.More() && !repeated.Contains(edge.Current())) edge.Next();
        if (!edge.More()) continue;
        const TopoDS_Face face = TopoDS::Face(edit->Value(faces.Current()));
        ShapeFix_Face fix(face);
        fix.Perform();
        align->Replace(face, fix.Face());
    }
    return align->Apply(once).Located(shape.Location());
}

}  // namespace geom
