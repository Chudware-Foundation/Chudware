#include "geom/cut_builder.h"

#include <BOPAlgo_BOP.hxx>
#include <BOPAlgo_BuilderSolid.hxx>
#include <BOPAlgo_PaveFiller.hxx>
#include <BOPAlgo_Tools.hxx>
#include <BOPDS_DS.hxx>
#include <BOPDS_FaceInfo.hxx>
#include <BOPDS_Interf.hxx>
#include <BOPDS_PaveBlock.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <IntTools_Context.hxx>
#include <Message_ProgressScope.hxx>
#include <NCollection_IndexedDataMap.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_DataMapOfShapeShape.hxx>
#include <TopTools_DataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>

#include <algorithm>
#include <numeric>
#include <utility>
#include <vector>

namespace geom {
namespace {

class CutBuilder : public BOPAlgo_BOP {
public:
    explicit CutBuilder(const Handle(NCollection_BaseAllocator)& allocator)
        : BOPAlgo_BOP(allocator) {}

protected:
    // Called once the faces are split and before the solids are rebuilt from them.
    void FillIn3DParts(TopTools_DataMapOfShapeShape& drafts,
                       const Message_ProgressRange& range) override {
        BOPAlgo_BOP::FillIn3DParts(drafts, range);
        if (!HasErrors()) keep_what_stays(drafts);
    }

    // What the kernel's own answers, in the same order. That one looks through every
    // intersection for each face and edge of the operands.
    const TopTools_ListOfShape& LocGenerated(const TopoDS_Shape& shape) override {
        myHistShapes.Clear();
        if (shape.IsNull()) return myHistShapes;
        const bool face = shape.ShapeType() == TopAbs_FACE;
        if (!face && shape.ShapeType() != TopAbs_EDGE) return myHistShapes;
        const int index = myDS->Index(shape);
        if (index < 0 || !myDS->ShapeInfo(index).HasReference()) return myHistShapes;
        const auto keep = [&](const TopoDS_Shape& made) {
            if (myMapShape.Contains(made)) myHistShapes.Append(made);
        };
        if (new_vertices_.empty()) {
            new_vertices_.resize(myDS->NbShapes());
            const auto collect = [&](const auto& meetings) {
                for (int i = 0; i < meetings.Length(); ++i) {
                    if (!meetings(i).HasIndexNew()) continue;
                    int vertex = meetings(i).IndexNew(), first, second;
                    myDS->HasShapeSD(vertex, vertex);
                    meetings(i).Indices(first, second);
                    for (const int of : {first, second}) {
                        std::vector<int>& known = new_vertices_[of];
                        if (std::find(known.begin(), known.end(), vertex) == known.end())
                            known.push_back(vertex);
                    }
                }
            };
            collect(myDS->InterfEE());
            collect(myDS->InterfEF());
        }
        for (const int vertex : new_vertices_[index]) keep(myDS->Shape(vertex));
        if (!face) return myHistShapes;
        const BOPDS_FaceInfo& info = myDS->FaceInfo(index);
        for (int i = 1; i <= info.PaveBlocksSc().Extent(); ++i)
            keep(myDS->Shape(info.PaveBlocksSc()(i)->Edge()));
        for (TColStd_MapOfInteger::Iterator it(info.VerticesSc()); it.More(); it.Next())
            keep(myDS->Shape(it.Value()));
        return myHistShapes;
    }

private:
    std::vector<std::vector<int>> new_vertices_;  // made where each shape meets another

    // The solids of `shapes`. False when two of one shape may meet: the kernel does not
    // intersect those with each other.
    bool solids_of(const TopTools_ListOfShape& shapes, std::vector<TopoDS_Shape>& out) const {
        TopTools_MapOfShape seen;
        for (const TopoDS_Shape& shape : shapes) {
            std::vector<Bnd_Box> boxes;
            for (TopExp_Explorer ex(shape, TopAbs_SOLID); ex.More(); ex.Next()) {
                if (!seen.Add(ex.Current())) return false;
                Bnd_Box box;
                for (TopExp_Explorer face(ex.Current(), TopAbs_FACE); face.More(); face.Next())
                    box.Add(myDS->ShapeInfo(myDS->Index(face.Current())).Box());
                if (box.IsOpen()) return false;
                for (const Bnd_Box& other : boxes)
                    if (!box.IsOut(other)) return false;
                boxes.push_back(box);
                out.push_back(ex.Current());
            }
        }
        return true;
    }

    // `faces` in the order in which the kernel comes to them when it builds shells: from each
    // one on over its edges to its neighbours.
    static std::vector<TopoDS_Shape> walk(const std::vector<TopoDS_Shape>& faces) {
        TopTools_IndexedDataMapOfShapeListOfShape users;
        for (const TopoDS_Shape& face : faces)
            TopExp::MapShapesAndAncestors(face, TopAbs_EDGE, TopAbs_FACE, users);
        std::vector<TopoDS_Shape> out;
        TopTools_MapOfShape seen;
        std::size_t at = 0;
        for (const TopoDS_Shape& start : faces) {
            if (seen.Add(start)) out.push_back(start);
            for (; at < out.size(); ++at)
                for (TopExp_Explorer edge(out[at], TopAbs_EDGE); edge.More(); edge.Next())
                    for (const TopoDS_Shape& next : users.FindFromKey(edge.Current()))
                        if (seen.Add(next)) out.push_back(next);
        }
        return out;
    }

    // Whether `faces`, already walked once, close up: every edge used by two of them, once in each
    // direction. After a failed intersection they need not, and the kernel then leaves the loose
    // ones out or puts them inside. `solid` is what BOPAlgo_BuilderSolid makes of them when they
    // are one plain shell with material inside, null when it takes the kernel to tell. The
    // kernel looks through all edges of a face for each of them, and classifies the result.
    static bool close_up(const std::vector<TopoDS_Shape>& faces, TopoDS_Shape& solid) {
        struct Edge {
            int face[2];  // in the order of `block`
            TopAbs_Orientation way[2];
            int uses;
        };
        const std::vector<TopoDS_Shape> block = walk(faces);
        NCollection_IndexedDataMap<TopoDS_Shape, Edge, TopTools_ShapeMapHasher> edges;
        for (int f = 0; f < static_cast<int>(block.size()); ++f)
            for (TopExp_Explorer ex(block[f], TopAbs_EDGE); ex.More(); ex.Next()) {
                const TopAbs_Orientation way = ex.Current().Orientation();
                Edge* edge = edges.ChangeSeek(ex.Current());
                if (!edge) {
                    edges.Add(ex.Current(), Edge{{f, f}, {way, way}, 1});
                } else if (++edge->uses == 2) {
                    edge->face[1] = f;
                    edge->way[1] = way;
                }
            }
        TopoDS_Shell shell;
        BRep_Builder builder;
        builder.MakeShell(shell);
        std::vector<char> added(block.size(), 0);
        std::vector<int> link(block.size());
        std::iota(link.begin(), link.end(), 0);
        const auto first = [&](int f) {
            while (link[f] != f) f = link[f] = link[link[f]];
            return f;
        };
        bool plain = true;
        std::size_t count = 0, parts = block.size();
        for (int i = 1; i <= edges.Extent(); ++i) {
            const Edge& edge = edges(i);
            const TopoDS_Edge& shape = TopoDS::Edge(edges.FindKey(i));
            const auto bounds = [](TopAbs_Orientation way) {
                return way == TopAbs_FORWARD || way == TopAbs_REVERSED;
            };
            if (edge.uses > 2 || !bounds(edge.way[0]) || !bounds(edge.way[1]) ||
                BRep_Tool::Degenerated(shape)) {
                plain = false;
                continue;
            }
            if (edge.uses != 2 || edge.way[0] == edge.way[1]) return false;
            if (edge.face[0] == edge.face[1]) {
                plain = plain && BRep_Tool::IsClosed(shape, TopoDS::Face(block[edge.face[0]]));
                continue;
            }
            for (const int f : edge.face)
                if (!added[f]) {
                    added[f] = 1;
                    ++count;
                    builder.Add(shell, block[f]);
                }
            const int a = first(edge.face[0]), b = first(edge.face[1]);
            if (a != b) {
                link[a] = b;
                --parts;
            }
        }
        if (!plain || parts != 1 || count != block.size()) return true;
        shell.Closed(Standard_True);
        TopoDS_Solid whole;
        builder.MakeSolid(whole);
        builder.Add(whole, shell);
        solid = whole;
        return true;
    }

    void keep_what_stays(TopTools_DataMapOfShapeShape& drafts) {
        TopTools_MapOfShape removed;                 // faces inside a tool
        TopTools_DataMapOfShapeShape tool_faces;     // each as the tool has it
        std::vector<TopoDS_Shape> bodies, tools;
        if (!solids_of(myArguments, bodies) || !solids_of(myTools, tools)) return;
        for (const TopoDS_Shape& tool : tools) {
            if (const TopTools_ListOfShape* in = myInParts.Seek(tool))
                for (const TopoDS_Shape& face : *in) removed.Add(face);
            const TopoDS_Shape* draft = drafts.Seek(tool);
            for (TopExp_Explorer ex(draft ? *draft : tool, TopAbs_FACE); ex.More(); ex.Next())
                if (!tool_faces.Bind(ex.Current(), ex.Current())) return;
        }
        for (TopTools_DataMapOfShapeShape::Iterator it(tool_faces); it.More(); it.Next())
            if (removed.Contains(it.Key())) return;  // tools that overlap

        std::vector<std::pair<TopoDS_Shape, TopoDS_Shape>> rebuilt;
        for (const TopoDS_Shape& solid : bodies) {
            const TopoDS_Shape* draft = drafts.Seek(solid);
            std::vector<TopoDS_Shape> all;
            TopTools_MapOfShape covered;  // those in the surface of a tool that lies behind them
            bool changed = false;
            for (TopExp_Explorer ex(draft ? *draft : solid, TopAbs_FACE); ex.More(); ex.Next()) {
                const TopoDS_Shape& face = ex.Current();
                const TopoDS_Shape* of_tool = tool_faces.Seek(face);
                if (of_tool && of_tool->Orientation() == face.Orientation()) covered.Add(face);
                changed = changed || removed.Contains(face) || covered.Contains(face);
                all.push_back(face);
            }
            if (const TopTools_ListOfShape* in = myInParts.Seek(solid))
                for (const TopoDS_Shape& face : *in) {
                    const TopoDS_Shape* of_tool = tool_faces.Seek(face);
                    if (!of_tool) return;
                    changed = true;
                    all.push_back(of_tool->Reversed());
                }
            if (!changed) continue;
            std::vector<TopoDS_Shape> kept;
            for (const TopoDS_Shape& face : walk(all))
                if (!removed.Contains(face) && !covered.Contains(face)) kept.push_back(face);
            if (!draft || kept.empty()) return;
            TopoDS_Shape plain;
            if (!close_up(kept, plain)) return;
            // The kernel has given a solid with its material outside a box without bounds.
            const bool inverted =
                myCheckInverted && myDS->ShapeInfo(myDS->Index(solid)).Box().IsWhole();
            if (!plain.IsNull() && !inverted) {
                rebuilt.push_back({solid, plain});
                continue;
            }
            TopTools_ListOfShape faces;
            for (const TopoDS_Shape& face : kept) faces.Append(face);
            BOPAlgo_BuilderSolid builder;
            builder.SetShapes(faces);
            builder.SetContext(myContext);
            builder.SetRunParallel(myRunParallel);
            builder.Perform();
            if (builder.HasErrors() || builder.Areas().Extent() != 1) return;
            const TopoDS_Shape& whole = builder.Areas().First();
            int bounding = 0;
            for (TopExp_Explorer ex(whole, TopAbs_FACE); ex.More(); ex.Next())
                if (ex.Current().Orientation() != TopAbs_INTERNAL) ++bounding;
            if (bounding != faces.Extent()) return;
            rebuilt.push_back({solid, whole});
        }
        for (const auto& [solid, whole] : rebuilt) {
            drafts.Bind(solid, whole);
            myInParts.UnBind(solid);
        }
        for (const TopoDS_Shape& tool : tools) {
            drafts.UnBind(tool);
            myInParts.UnBind(tool);
        }
    }
};

}  // namespace

void CutOperation::Build(const Message_ProgressRange& range) {
    NotDone();
    Clear();
    if (myArguments.IsEmpty() || myTools.IsEmpty()) {
        BRepAlgoAPI_Cut::Build(range);  // reports the error
        return;
    }
    Message_ProgressScope steps(range, nullptr, 100);
    TopTools_ListOfShape all = myArguments;
    for (const TopoDS_Shape& tool : myTools) all.Append(tool);
    IntersectShapes(all, steps.Next(70));
    if (HasErrors()) return;
    CutBuilder* builder = new CutBuilder(myAllocator);
    builder->SetArguments(myArguments);
    builder->SetTools(myTools);
    builder->SetOperation(myOperation);
    myBuilder = builder;
    BuildResult(steps.Next(30));
}

}  // namespace geom
