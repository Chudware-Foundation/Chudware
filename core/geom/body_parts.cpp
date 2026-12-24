#include "geom/body_parts.h"

#include <algorithm>
#include <limits>
#include <map>
#include <tuple>

#include <BRepTools.hxx>
#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Geom_Plane.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopTools_MapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Iterator.hxx>

namespace geom {
namespace {

// With fewer holes than this, taking the body apart costs more than it saves.
constexpr int kManyHoles = 24;

TopoDS_Shape forward(const TopoDS_Shape& s) { return s.Oriented(TopAbs_FORWARD); }

// The only child of `s`, or null when it does not have exactly one.
TopoDS_Shape only_child(const TopoDS_Shape& s) {
    return s.NbChildren() == 1 ? TopoDS_Iterator(s).Value() : TopoDS_Shape();
}

}  // namespace

BodyParts::BodyParts(const TopoDS_Shape& body) {
    solid_ = body;
    while (!solid_.IsNull() && solid_.ShapeType() == TopAbs_COMPOUND) solid_ = only_child(solid_);
    if (solid_.IsNull() || solid_.ShapeType() != TopAbs_SOLID) return;
    shell_ = only_child(solid_);
    if (shell_.IsNull() || shell_.ShapeType() != TopAbs_SHELL) return;

    // Faces that share a corner, and edges of one wire of a flat face, stay together.
    NCollection_DataMap<TopoDS_Shape, int, TopTools_ShapeMapHasher> vertices;
    std::vector<int> group;
    const auto group_of = [&](int v) {
        while (group[v] != v) v = group[v] = group[group[v]];
        return v;
    };
    const auto tie = [&](const TopoDS_Shape& s) {
        int first = -1;
        for (TopExp_Explorer v(s, TopAbs_VERTEX); v.More(); v.Next()) {
            const int* known = vertices.Seek(v.Current());
            const int at = known ? *known : static_cast<int>(group.size());
            if (!known) {
                vertices.Bind(v.Current(), at);
                group.push_back(at);
            }
            if (first < 0) first = at;
            else group[group_of(at)] = group_of(first);
        }
        return first;
    };
    std::vector<int> corner;  // any vertex of each face that is not flat
    std::vector<int> rest;    // a vertex of each flat face's outer wire
    for (TopoDS_Iterator it(shell_); it.More(); it.Next()) {
        if (it.Value().ShapeType() != TopAbs_FACE) return;
        const TopoDS_Face face = TopoDS::Face(it.Value());
        faces_.push_back(face);
        wires_.emplace_back();
        corner.push_back(-1);
        const bool flat = face.NbChildren() > kManyHoles &&
                          !Handle(Geom_Plane)::DownCast(BRep_Tool::Surface(face)).IsNull();
        if (!flat) {
            corner.back() = tie(face);
            if (corner.back() < 0) return;
            continue;
        }
        const TopoDS_Shape outer = BRepTools::OuterWire(TopoDS::Face(forward(face)));
        for (TopoDS_Iterator wire(forward(face)); wire.More(); wire.Next()) {
            const int at = wire.Value().ShapeType() == TopAbs_WIRE ? tie(wire.Value()) : -1;
            if (at < 0) return;
            wires_.back().push_back({wire.Value(), at, wire.Value().IsSame(outer)});
            if (wires_.back().back().outer) rest.push_back(at);
        }
    }
    if (rest.empty()) return;

    std::map<int, int> numbers;  // of each group; the rest of the body has kRest
    for (const int at : rest) numbers[group_of(at)] = kRest;
    const auto number = [&](int vertex) {
        const auto [it, fresh] = numbers.try_emplace(group_of(vertex), 0);
        if (fresh) {
            it->second = static_cast<int>(features_.size());
            features_.emplace_back();
        }
        return it->second;
    };
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        owner_.push_back(corner[i] < 0 ? kRest : number(corner[i]));
        if (owner_[i] != kRest) features_[owner_[i]].push_back(i);
        for (Wire& wire : wires_[i]) wire.feature = number(wire.feature);
    }
    for (NCollection_DataMap<TopoDS_Shape, int, TopTools_ShapeMapHasher>::Iterator v(vertices);
         v.More(); v.Next())
        vertex_owner_.Bind(v.Key(), number(v.Value()));
}

int BodyParts::feature_of(const TopoDS_Edge& edge) const {
    const int* owner = vertex_owner_.Seek(TopExp_Explorer(edge, TopAbs_VERTEX).Current());
    return owner ? *owner : kRest;
}

BodyParts::Piece BodyParts::with(std::vector<int> features) const {
    std::vector<char> in(features_.size(), 0);
    for (const int f : features) in[static_cast<std::size_t>(f)] = 1;
    const auto wanted = [&](int f) { return f == kRest || in[static_cast<std::size_t>(f)]; };
    Piece out;
    out.features = std::move(features);
    BRep_Builder builder;
    TopoDS_Shape shell = shell_.EmptyCopied();
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        TopoDS_Face face;
        if (is_flat(i)) {
            face = TopoDS::Face(forward(faces_[i]).EmptyCopied());
            for (const Wire& wire : wires_[i])
                if (wanted(wire.feature)) builder.Add(face, wire.shape);
            face.Orientation(faces_[i].Orientation());
        } else if (wanted(owner_[i])) {
            face = faces_[i];
        }
        out.faces.push_back(face);
        if (!face.IsNull()) builder.Add(shell, face);
    }
    shell.Closed(shell_.Closed());
    out.solid = solid_.EmptyCopied();
    builder.Add(out.solid, shell);
    return out;
}

TopoDS_Shape BodyParts::join(const std::vector<Piece>& pieces,
                             const std::vector<BRepBuilderAPI_MakeShape*>& ops,
                             const std::vector<TopoDS_Edge>& edges,
                             std::vector<Handle(BRepTools_History)>& histories) const {
    struct Made {
        // OCCT puts the outer wire first if it kept part of an edge, then the entirely new ones,
        // each by the first of `edges` it comes from.
        bool fresh;
        std::size_t turn;
        TopoDS_Shape wire;
    };
    struct Flat {
        TopoDS_Shape image;  // the face as one of the pieces has it, null while unchanged
        std::vector<char> replaced;
        std::vector<Made> made;
        NCollection_DataMap<TopoDS_Shape, std::size_t, TopTools_ShapeMapHasher> wire_of;  // edges
    };
    std::vector<Flat> flats(faces_.size());
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        flats[i].replaced.assign(wires_[i].size(), 0);
        for (std::size_t w = 0; w < wires_[i].size(); ++w)
            for (TopoDS_Iterator e(wires_[i][w].shape); e.More(); e.Next())
                flats[i].wire_of.Bind(e.Value(), w);
    }
    std::vector<TopTools_ListOfShape> images(faces_.size());  // of every other face
    for (std::size_t i = 0; i < faces_.size(); ++i)
        if (!is_flat(i)) images[i].Append(faces_[i]);
    TopTools_ListOfShape fresh;

    TopoDS_Shape blank_shell, blank_solid, blank_body;
    for (std::size_t p = 0; p < pieces.size(); ++p) {
        const Piece& piece = pieces[p];
        const TopoDS_Shape result = ops[p]->Shape();
        TopoDS_Shape solid = result;
        if (solid.ShapeType() == TopAbs_COMPOUND) solid = only_child(solid);
        const TopoDS_Shape shell =
            !solid.IsNull() && solid.ShapeType() == TopAbs_SOLID ? only_child(solid) : TopoDS_Shape();
        if (shell.IsNull() || shell.ShapeType() != TopAbs_SHELL) return {};
        if (p == 0) {
            blank_shell = shell.EmptyCopied();
            blank_shell.Closed(shell.Closed());
            blank_solid = solid.EmptyCopied();
            if (result.ShapeType() == TopAbs_COMPOUND) blank_body = result.EmptyCopied();
        }
        TopTools_IndexedMapOfShape after;  // with the orientation each face has in the shell
        for (TopoDS_Iterator it(shell); it.More(); it.Next()) after.Add(it.Value());
        std::vector<char> here(features_.size(), 0);
        for (const int f : piece.features) here[static_cast<std::size_t>(f)] = 1;
        const auto changes = [&](int f) {
            return f == kRest ? p == 0 : here[static_cast<std::size_t>(f)] != 0;
        };
        NCollection_DataMap<TopoDS_Shape, std::size_t, TopTools_ShapeMapHasher> turns;
        for (std::size_t i = edges.size(); i-- > 0;) {
            if (!changes(feature_of(edges[i]))) continue;
            for (TopTools_ListIteratorOfListOfShape it(ops[p]->Generated(edges[i])); it.More(); it.Next())
                for (TopExp_Explorer e(it.Value(), TopAbs_EDGE); e.More(); e.Next())
                    turns.Bind(e.Current(), i);
        }
        TopTools_MapOfShape known;
        for (std::size_t i = 0; i < faces_.size(); ++i) {
            const TopoDS_Face& before = piece.faces[i];
            if (before.IsNull()) continue;
            TopTools_ListOfShape now;
            for (TopTools_ListIteratorOfListOfShape it(ops[p]->Modified(before)); it.More(); it.Next())
                if (const int at = after.FindIndex(it.Value())) now.Append(after(at));
            if (now.IsEmpty() && after.Contains(before)) now.Append(before);
            for (TopTools_ListIteratorOfListOfShape it(now); it.More(); it.Next()) known.Add(it.Value());
            const bool unchanged = now.Extent() == 1 && now.First().IsSame(before);
            if (!is_flat(i)) {
                if (owner_[i] == kRest && p > 0) {
                    if (!unchanged) return {};
                } else {
                    images[i] = now;
                }
                continue;
            }
            if (unchanged) continue;
            if (now.Extent() != 1 || now.First().Orientation() != before.Orientation()) return {};
            // Which of the wires the piece had are still there, edge for edge, and which are new.
            Flat& flat = flats[i];
            flat.image = now.First();
            TopTools_MapOfShape left;
            for (std::size_t w = 0; w < wires_[i].size(); ++w) {
                if (!changes(wires_[i][w].feature)) continue;
                for (TopoDS_Iterator e(wires_[i][w].shape); e.More(); e.Next()) {
                    left.Add(e.Value());
                    for (TopTools_ListIteratorOfListOfShape it(ops[p]->Modified(e.Value())); it.More();
                         it.Next())
                        left.Add(it.Value());
                }
            }
            std::vector<char> kept(wires_[i].size(), 0);
            std::size_t replaced = flat.made.size();
            for (TopoDS_Iterator w(forward(now.First())); w.More(); w.Next()) {
                std::size_t same = wires_[i].size();
                bool old = true;
                for (TopoDS_Iterator e(w.Value()); e.More() && old; e.Next()) {
                    const std::size_t* at = flat.wire_of.Seek(e.Value());
                    old = at && (same == wires_[i].size() || same == *at);
                    if (old) same = *at;
                }
                if (old && same < wires_[i].size() &&
                    wires_[i][same].shape.NbChildren() == w.Value().NbChildren()) {
                    kept[same] = 1;
                    continue;
                }
                Made& made = flat.made.emplace_back(
                    Made{true, std::numeric_limits<std::size_t>::max(), w.Value()});
                for (TopoDS_Iterator e(w.Value()); e.More(); e.Next()) {
                    made.fresh = made.fresh && !left.Contains(e.Value());
                    if (const std::size_t* at = turns.Seek(e.Value()))
                        made.turn = std::min(made.turn, *at);
                }
            }
            for (std::size_t w = 0; w < wires_[i].size(); ++w) {
                const int f = wires_[i][w].feature;
                if (kept[w] || (f != kRest && !changes(f))) continue;
                if (!changes(f)) return {};
                for (TopoDS_Iterator e(wires_[i][w].shape); e.More() && !wires_[i][w].outer; e.Next())
                    if (ops[p]->Generated(e.Value()).IsEmpty()) return {};
                flat.replaced[w] = 1;
                ++replaced;
            }
            if (replaced != flat.made.size()) return {};
        }
        for (int i = 1; i <= after.Extent(); ++i)
            if (!known.Contains(after(i))) fresh.Append(after(i));
        TopTools_ListOfShape args;
        args.Append(piece.solid);
        histories.push_back(new BRepTools_History(args, *ops[p]));
    }

    BRep_Builder builder;
    TopoDS_Compound all;
    builder.MakeCompound(all);
    TopoDS_Shape start;  // the first face that changed
    Handle(BRepTools_History) flat_history = new BRepTools_History();
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        Flat& flat = flats[i];
        if (is_flat(i)) {
            TopoDS_Shape face = faces_[i];
            if (!flat.image.IsNull()) {
                std::stable_sort(flat.made.begin(), flat.made.end(),
                                 [](const Made& a, const Made& b) {
                                     return std::tie(a.fresh, a.turn) < std::tie(b.fresh, b.turn);
                                 });
                face = forward(flat.image).EmptyCopied();
                // OCCT puts the wires that stayed after the first new one.
                if (!flat.made.empty()) builder.Add(face, flat.made.front().wire);
                for (std::size_t w = 0; w < wires_[i].size(); ++w)
                    if (!flat.replaced[w]) builder.Add(face, wires_[i][w].shape);
                for (std::size_t m = 1; m < flat.made.size(); ++m) builder.Add(face, flat.made[m].wire);
                face.Orientation(faces_[i].Orientation());
                flat_history->AddModified(faces_[i], face);
            }
            images[i].Append(face);
        }
        for (TopTools_ListIteratorOfListOfShape it(images[i]); it.More(); it.Next()) {
            builder.Add(all, it.Value());
            if (start.IsNull() && !it.Value().IsSame(faces_[i])) start = it.Value();
        }
    }
    for (TopTools_ListIteratorOfListOfShape it(fresh); it.More(); it.Next())
        builder.Add(all, it.Value());
    if (start.IsNull()) return {};
    histories.push_back(flat_history);

    // OCCT walks from face to face across the edges.
    TopTools_IndexedDataMapOfShapeListOfShape users;
    TopExp::MapShapesAndAncestors(all, TopAbs_EDGE, TopAbs_FACE, users);
    TopTools_IndexedMapOfShape order;
    order.Add(start);
    for (int i = 1; i <= order.Extent(); ++i)
        for (TopExp_Explorer e(order(i), TopAbs_EDGE); e.More(); e.Next())
            for (TopTools_ListIteratorOfListOfShape it(users.FindFromKey(e.Current())); it.More();
                 it.Next())
                order.Add(it.Value());
    if (order.Extent() != all.NbChildren()) return {};
    for (int i = 1; i <= order.Extent(); ++i) builder.Add(blank_shell, order(i));
    builder.Add(blank_solid, blank_shell);
    if (blank_body.IsNull()) return blank_solid;
    builder.Add(blank_body, blank_solid);
    return blank_body;
}

}  // namespace geom
