#include "geom/near_part.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Iterator.hxx>

#include <functional>
#include <map>
#include <mutex>
#include <numeric>
#include <set>
#include <utility>
#include <vector>

// The faces are cut apart at the inner wires of the flat ones. A piece whose whole border is
// such wires of faces that stay can be left out: each of those faces then simply goes on where
// the wire was. What changes lies inside the box of the piece.
namespace chudware::geom {
namespace {
constexpr int kFewFaces = 24;  // not worth it below
constexpr double kMargin = 0.01;  // mm
}  // namespace

struct NearPart::Data {
    struct Loop {
        int face, wire;  // the wire's place among the children of the face
        int piece;       // on its other side
        Bnd_Box box;
    };
    struct Removable {
        Bnd_Box box;              // of the piece and those that go with it
        std::vector<int> pieces;
    };
    TopoDS_Shape whole;
    TopoDS_Shape solid;  // the same, not placed: the boxes of a turned part are larger
    std::once_flag once;
    int faces = 0;
    std::vector<int> piece_of;  // by face
    std::vector<Loop> loops;
    std::vector<Removable> removable;

    void find();
};

NearPart::NearPart(const TopoDS_Shape& solid) : data_(std::make_unique<Data>()) {
    data_->whole = solid;
    data_->solid = solid.Located(TopLoc_Location());
}
NearPart::~NearPart() = default;

void NearPart::Data::find() {
    TopTools_IndexedMapOfShape index;
    int n = 0;
    for (TopExp_Explorer it(solid, TopAbs_FACE); it.More(); it.Next(), ++n) index.Add(it.Current());
    if (n < kFewFaces || index.Extent() != n || solid.ShapeType() != TopAbs_SOLID) return;
    std::vector<Bnd_Box> boxes(n);
    for (int f = 0; f < n; ++f) BRepBndLib::Add(index(f + 1), boxes[f], Standard_False);
    TopTools_IndexedDataMapOfShapeListOfShape owners;
    TopExp::MapShapesAndAncestors(solid, TopAbs_EDGE, TopAbs_FACE, owners);
    const auto faces_of = [&](const TopoDS_Shape& edge) {
        std::set<int> found;
        for (const TopoDS_Shape& face : owners.FindFromKey(edge)) found.insert(index.FindIndex(face) - 1);
        return found;
    };
    std::vector<int> group(n);
    std::iota(group.begin(), group.end(), 0);
    const std::function<int(int)> root = [&](int i) { return group[i] == i ? i : group[i] = root(group[i]); };
    TopTools_IndexedMapOfShape cut;  // the edges of the loops
    std::vector<int> behind;         // by loop: a face on its other side
    for (int f = 0; f < n; ++f) {
        const TopoDS_Face& face = TopoDS::Face(index(f + 1));
        int wires = 0;
        for (TopoDS_Iterator it(face); it.More(); it.Next()) ++wires;
        if (wires < 2 || BRepAdaptor_Surface(face, Standard_False).GetType() != GeomAbs_Plane) continue;
        const TopoDS_Wire outer = BRepTools::OuterWire(face);
        if (outer.IsNull()) continue;
        int wire = 0;
        for (TopoDS_Iterator it(face); it.More(); it.Next(), ++wire) {
            if (it.Value().ShapeType() != TopAbs_WIRE || it.Value().IsSame(outer)) continue;
            std::set<int> others;
            Bnd_Box box;
            bool usable = true;
            for (TopExp_Explorer edge(it.Value(), TopAbs_EDGE); edge.More() && usable; edge.Next()) {
                std::set<int> two = faces_of(edge.Current());
                usable = two.size() == 2 && two.erase(f) == 1 && !cut.Contains(edge.Current());
                if (!usable) break;
                others.insert(*two.begin());
                BRepBndLib::Add(edge.Current(), box, Standard_False);
            }
            if (!usable || others.empty() || box.IsVoid()) continue;
            for (TopExp_Explorer edge(it.Value(), TopAbs_EDGE); edge.More(); edge.Next()) cut.Add(edge.Current());
            for (const int other : others) group[root(other)] = root(*others.begin());
            loops.push_back({f, wire, -1, box});
            behind.push_back(*others.begin());
        }
    }
    for (int e = 1; e <= owners.Extent(); ++e) {
        if (cut.Contains(owners.FindKey(e))) continue;
        const std::set<int> joined = faces_of(owners.FindKey(e));
        for (const int f : joined) group[root(f)] = root(*joined.begin());
    }
    std::map<int, int> piece;  // by root
    for (int f = 0; f < n; ++f) piece_of.push_back(piece.emplace(root(f), piece.size()).first->second);
    std::vector<std::vector<int>> inside(piece.size());  // the pieces behind its loops
    for (std::size_t k = 0; k < loops.size(); ++k) {
        Loop& loop = loops[k];
        loop.piece = piece_of[behind[k]];
        inside[piece_of[loop.face]].push_back(loop.piece);
    }
    for (int p = 0; p < static_cast<int>(piece.size()); ++p) {
        // A piece takes along what is behind its own loops.
        std::vector<int> all{p};
        std::vector<char> with(piece.size(), 0);
        with[p] = 1;
        for (std::size_t k = 0; k < all.size(); ++k)
            for (const int next : inside[all[k]])
                if (!std::exchange(with[next], 1)) all.push_back(next);
        const auto taken = [&](int q) { return with[q] != 0; };
        Bnd_Box box;
        int count = 0;
        for (int f = 0; f < n; ++f)
            if (taken(piece_of[f])) box.Add(boxes[f]), ++count;
        if (count == n) continue;
        // Nothing else may pass through the space that changes.
        std::vector<const Loop*> border;
        for (const Loop& loop : loops)
            if (taken(loop.piece) && !taken(piece_of[loop.face])) border.push_back(&loop);
        bool free = !border.empty();
        for (int f = 0; f < n && free; ++f) {
            if (taken(piece_of[f])) continue;
            bool owner = false;
            for (const Loop* loop : border) owner = owner || loop->face == f;
            if (!owner) free = boxes[f].IsOut(box);
            else
                for (const Loop* loop : border)
                    free = free && (loop->face == f || boxes[f].IsOut(loop->box));
        }
        if (free) removable.push_back({box, std::move(all)});
    }
    faces = n;
}

TopoDS_Shape NearPart::close_to(const Bnd_Box& region) const {
    Data& d = *data_;
    std::call_once(d.once, [&d] {
        try {
            d.find();
        } catch (const Standard_Failure&) {
            d.removable.clear();
        }
    });
    if (d.removable.empty() || region.IsVoid()) return d.whole;
    Bnd_Box close = region.Transformed(d.whole.Location().Transformation().Inverted());
    close.Enlarge(kMargin);
    std::vector<char> gone(d.faces, 0);  // by piece
    for (const Data::Removable& one : d.removable)
        if (one.box.IsOut(close))
            for (const int piece : one.pieces) gone[piece] = 1;
    int left_out = 0;
    for (const int piece : d.piece_of) left_out += gone[piece];
    if (2 * left_out < d.faces) return d.whole;
    std::set<std::pair<int, int>> dropped;  // face, wire
    std::set<int> changed;
    for (const Data::Loop& loop : d.loops)
        if (gone[loop.piece] && !gone[d.piece_of[loop.face]]) {
            dropped.emplace(loop.face, loop.wire);
            changed.insert(loop.face);
        }
    try {
        const BRep_Builder build;
        int f = 0;
        // Add() takes the place and orientation of the parent off again.
        TopoDS_Shape result = d.solid.EmptyCopied();
        for (TopoDS_Iterator shell(d.solid); shell.More(); shell.Next()) {
            if (shell.Value().ShapeType() != TopAbs_SHELL) return d.whole;
            TopoDS_Shape kept = shell.Value().EmptyCopied();
            bool any = false;
            for (TopoDS_Iterator face(shell.Value()); face.More(); face.Next(), ++f) {
                if (gone[d.piece_of[f]]) continue;
                any = true;
                if (!changed.count(f)) {
                    build.Add(kept, face.Value());
                    continue;
                }
                TopoDS_Shape filled = face.Value().EmptyCopied();
                int w = 0;
                for (TopoDS_Iterator wire(face.Value()); wire.More(); wire.Next(), ++w)
                    if (!dropped.count({f, w})) build.Add(filled, wire.Value());
                build.Add(kept, filled);
            }
            if (!any) return d.whole;
            kept.Closed(shell.Value().Closed());
            build.Add(result, kept);
        }
        return f == d.faces ? result.Moved(d.whole.Location()) : d.whole;
    } catch (const Standard_Failure&) {
        return d.whole;
    }
}

}  // namespace chudware::geom
