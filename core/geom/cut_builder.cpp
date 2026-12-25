#include "geom/cut_builder.h"

#include <BOPAlgo_BOP.hxx>
#include <BOPAlgo_BuilderSolid.hxx>
#include <BOPAlgo_PaveFiller.hxx>
#include <BOPAlgo_Tools.hxx>
#include <BOPDS_DS.hxx>
#include <Bnd_Box.hxx>
#include <IntTools_Context.hxx>
#include <Message_ProgressScope.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_DataMapOfShapeShape.hxx>
#include <TopTools_DataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Shell.hxx>
#include <TopoDS_Solid.hxx>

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

private:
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
            TopTools_ListOfShape faces;
            for (const TopoDS_Shape& face : walk(all))
                if (!removed.Contains(face) && !covered.Contains(face)) faces.Append(face);
            if (!draft || faces.IsEmpty()) return;
            BOPAlgo_BuilderSolid builder;
            builder.SetShapes(faces);
            builder.SetContext(myContext);
            builder.SetRunParallel(myRunParallel);
            builder.Perform();
            if (builder.HasErrors() || builder.Areas().Extent() != 1) return;
            // After a failed intersection the faces need not close up. The kernel then leaves the
            // loose ones out or puts them inside.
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
