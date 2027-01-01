#include "geom/assembly_clearance.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Splitter.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepTools.hxx>
#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <GeomAbs_SurfaceType.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <TopTools_MapOfOrientedShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Ax2.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Pnt2d.hxx>
#include <gp_Pln.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>
#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "geom/booleans.h"
#include "geom/swept_mesh.h"

namespace chudware::geom::clearance {
namespace {
using json = nlohmann::json;
constexpr double kAlong = 1e-9;  // sine of an angle that counts as parallel

void require(bool condition, const std::string& message) {
    if (!condition) throw std::invalid_argument(message);
}
double number(const json& value, const char* label) {
    require(value.is_number(), std::string(label) + " must be a number");
    const double n = value.get<double>();
    require(std::isfinite(n), std::string(label) + " must be finite");
    return n;
}
double positive(const json& value, const char* label) {
    double n = number(value, label);
    require(n > 0, std::string(label) + " must be positive");
    return n;
}
gp_Vec vector3(const json& value, const char* label) {
    require(value.is_array() && value.size() == 3, std::string(label) + " must contain three numbers");
    return gp_Vec(number(value[0], label), number(value[1], label), number(value[2], label));
}
gp_Pnt point3(const json& value, const char* label) {
    const gp_Vec v = vector3(value, label);
    return gp_Pnt(v.X(), v.Y(), v.Z());
}
gp_Dir direction(const json& value, const char* label) {
    const gp_Vec v = vector3(value, label);
    require(v.Magnitude() > 1e-12, std::string(label) + " must be nonzero");
    return gp_Dir(v);
}
std::set<std::string> ignored(const json& params, const std::vector<Member>& members) {
    std::set<std::string> result;
    if (!params.contains("ignore")) return result;
    require(params["ignore"].is_array() && params["ignore"].size() <= 256, "ignore must be an array of at most 256 IDs");
    for (const auto& item : params["ignore"]) {
        require(item.is_string(), "ignore must contain IDs");
        const auto id = item.get<std::string>();
        bool found = false;
        for (const auto& m : members) found |= m.id == id;
        require(found, "unknown ignored component: " + id);
        result.insert(id);
    }
    return result;
}
double threshold(const json& params) {
    double t = params.contains("min_overlap_mm3") ? number(params["min_overlap_mm3"], "min_overlap_mm3") : 1e-6;
    require(t >= 0, "min_overlap_mm3 must be nonnegative");
    return t;
}
bool has_solid(const TopoDS_Shape& shape) {
    return !shape.IsNull() && TopExp_Explorer(shape, TopAbs_SOLID).More();
}
double volume(const TopoDS_Shape& shape) {
    if (shape.IsNull()) return 0;
    GProp_GProps props;
    BRepGProp::VolumeProperties(shape, props);
    const double result = std::abs(props.Mass());
    if (!std::isfinite(result)) throw std::runtime_error("volume_failed");
    return result;
}
struct PartChecks {
    TopTools_MapOfOrientedShape seen, bounded;
};
// Use analytic, tolerance-expanded bounds. A box around the faces of an
// inverted solid does not bound its material, which includes infinity.
// When the proof fails, keep the original Boolean and its failure reporting.
Bnd_Box material_bounds(const TopoDS_Shape& shape, PartChecks* parts = nullptr) {
    Bnd_Box fallback;
    fallback.SetWhole();
    if (shape.IsNull()) return fallback;
    try {
        // Rigid instances share validity and inside/outside orientation, but
        // every placement needs its own world-space box.
        const auto& tr = shape.Location().Transformation();
        const auto key = tr.ScaleFactor() == 1.0 && !tr.IsNegative()
            ? shape.Located(TopLoc_Location()) : shape;
        // A full validity check can cost more than one Common. Defer it
        // until a second probe or a second instance can amortize that cost.
        if (parts && parts->seen.Add(key)) return {};
        if (!parts || !parts->bounded.Contains(key)) {
            if (!BRepCheck_Analyzer(shape).IsValid()) return fallback;
            for (TopExp_Explorer it(shape, TopAbs_SOLID); it.More(); it.Next()) {
                BRepClass3d_SolidClassifier classifier(it.Current());
                classifier.PerformInfinitePoint(Precision::Confusion());
                if (classifier.State() != TopAbs_OUT) return fallback;
            }
            if (parts) parts->bounded.Add(key);
        }
        Bnd_Box box;
        BRepBndLib::Add(shape, box, Standard_False);
        if (box.IsVoid() || box.IsOpen() || !std::isfinite(box.SquareExtent())) return fallback;
        return box;
    } catch (const Standard_Failure&) { return fallback; }
      catch (const std::exception&) { return fallback; }
}
// Per report only. Resolve bounds on first use so ignored members and members
// after a first blocker never trigger kernel work.
struct OverlapChecks {
    explicit OverlapChecks(const std::vector<Member>& input) : members(input), boxes(input.size()) {}
    const std::vector<Member>& members;
    std::vector<Bnd_Box> boxes;
    PartChecks parts;

    const Bnd_Box& box_of(std::size_t i) {
        Bnd_Box& box = boxes[i];
        if (box.IsVoid()) {
            if (!has_solid(members[i].shape)) throw std::runtime_error("missing_solid");
            box = material_bounds(members[i].shape, &parts);
        }
        return box;
    }
    double overlap(const TopoDS_Shape& tool, Bnd_Box& bounds, std::size_t i) {
        const auto& shape = members[i].shape;
        const Bnd_Box& box = box_of(i);
        if (!box.IsVoid() && !box.IsWhole()) {
            if (bounds.IsVoid()) bounds = material_bounds(tool);
            if (bounds.IsOut(box)) return 0;
        }
        // ::geom::common leaves the open parts as they are.
        const TopoDS_Shape shared = ::geom::common(tool, shape);
        if (shared.IsNull()) throw std::runtime_error("common_failed");
        return volume(shared);
    }
};
// The planes that cut a face along its outline as seen in direction d: where it turns from
// facing forward to facing back, its prism would fold over itself. Nothing for a surface whose
// outline is not plane or not known; its prism may then be refused as invalid.
std::optional<std::vector<gp_Pln>> outline_planes(const BRepAdaptor_Surface& surface, const gp_Dir& d) {
    const auto across = [&](const gp_Dir& axis) { return gp_Vec(d) - gp_Vec(axis) * d.Dot(axis); };
    using Planes = std::vector<gp_Pln>;
    switch (surface.GetType()) {
        case GeomAbs_Plane: return Planes{};
        case GeomAbs_Cylinder: {
            const gp_Ax1 axis = surface.Cylinder().Axis();
            return Planes{gp_Pln(axis.Location(), gp_Dir(across(axis.Direction())))};
        }
        case GeomAbs_Cone: {
            const gp_Cone cone = surface.Cone();
            const gp_Dir axis = cone.Axis().Direction();
            const gp_Vec side = across(axis);
            const double tilt = std::tan(cone.SemiAngle()) * d.Dot(axis), reach = side.Magnitude();
            if (std::abs(tilt) >= reach) return Planes{};  // all of it faces the same way
            // The two outline lines meet in the apex.
            const gp_Vec middle = side * (std::sin(cone.SemiAngle()) * tilt / (reach * reach)) +
                                  gp_Vec(axis) * std::cos(cone.SemiAngle());
            return Planes{gp_Pln(cone.Apex(), gp_Dir(gp_Vec(axis).Crossed(side).Crossed(middle)))};
        }
        case GeomAbs_Sphere: return Planes{gp_Pln(surface.Sphere().Location(), d)};
        case GeomAbs_Torus: {
            const gp_Torus torus = surface.Torus();
            const gp_Dir axis = torus.Axis().Direction();
            const gp_Pnt centre = torus.Location();
            const gp_Vec side = across(axis), up = gp_Vec(axis) * torus.MinorRadius();
            if (side.Magnitude() < kAlong) return Planes{gp_Pln(centre, axis)};
            if (std::abs(d.Dot(axis)) < kAlong)
                return Planes{gp_Pln(centre, gp_Dir(side)), gp_Pln(centre.Translated(up), axis),
                              gp_Pln(centre.Translated(-up), axis)};
            return std::nullopt;
        }
        default: return std::nullopt;
    }
}
std::vector<TopoDS_Face> cut_face(const TopoDS_Face& face, const std::vector<gp_Pln>& planes) {
    if (planes.empty()) return {face};
    Bnd_Box box;
    BRepBndLib::Add(face, box, Standard_False);
    const double size = std::sqrt(box.SquareExtent());
    const gp_Pnt low = box.CornerMin(), high = box.CornerMax();
    const gp_Pnt centre((low.XYZ() + high.XYZ()) / 2);
    TopTools_ListOfShape args, tools;
    args.Append(face);
    for (gp_Pln plane : planes) {
        if (plane.Distance(centre) > size) continue;
        plane.SetLocation(centre.Translated(gp_Vec(plane.Axis().Direction()) *
            -gp_Vec(plane.Location(), centre).Dot(gp_Vec(plane.Axis().Direction()))));
        tools.Append(BRepBuilderAPI_MakeFace(plane, -size, size, -size, size).Face());
    }
    if (tools.IsEmpty()) return {face};
    BRepAlgoAPI_Splitter split;
    split.SetArguments(args);
    split.SetTools(tools);
    split.Build();
    if (!split.IsDone()) throw std::runtime_error("face_split_failed");
    std::vector<TopoDS_Face> pieces;
    for (TopExp_Explorer it(split.Shape(), TopAbs_FACE); it.More(); it.Next())
        pieces.push_back(TopoDS::Face(it.Current()));
    if (pieces.empty()) throw std::runtime_error("face_split_failed");
    return pieces;
}
// A face that only slides along itself sweeps nothing.
bool slides(const BRepAdaptor_Surface& surface, const gp_Vec& displacement) {
    if (surface.GetType() == GeomAbs_Plane)
        return gp_Vec(surface.Plane().Axis().Direction()).Dot(displacement) == 0.0;
    return surface.GetType() == GeomAbs_Cylinder &&
           gp_Vec(surface.Cylinder().Axis().Direction()).Crossed(displacement).Magnitude() <=
               kAlong * displacement.Magnitude();
}
struct FacePoint { gp_Pnt at; double forward; };  // forward: outward normal along the move
std::vector<FacePoint> face_points(const TopoDS_Face& face, const gp_Dir& d) {
    const BRepAdaptor_Surface surface(face);
    double u0, u1, v0, v1;
    BRepTools::UVBounds(face, u0, u1, v0, v1);
    constexpr int n = 5;
    std::vector<FacePoint> points;
    for (int i = 0; i < n; ++i) for (int j = 0; j < n; ++j) {
        const gp_Pnt2d uv(u0 + (u1 - u0) * (i + 0.5) / n, v0 + (v1 - v0) * (j + 0.5) / n);
        if (BRepClass_FaceClassifier(face, uv, Precision::PConfusion()).State() != TopAbs_IN) continue;
        gp_Pnt p;
        gp_Vec du, dv;
        surface.D1(uv.X(), uv.Y(), p, du, dv);
        gp_Vec normal = du.Crossed(dv);
        if (normal.Magnitude() < 1e-12) continue;
        if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
        points.push_back({p, normal.Normalized().Dot(gp_Vec(d))});
    }
    return points;
}
std::string error_message(const Standard_Failure& e) {
    return e.GetMessageString() ? e.GetMessageString() : "kernel_failure";
}
// One part of the space that a move passes: the part itself, or the prism of a face.
struct SweptPiece {
    TopoDS_Shape solid;       // null when the kernel cannot build it: see `reason`
    std::string reason;
    Bnd_Box box;              // holds the piece, built or not
    std::vector<gp_Pnt> within;  // some points inside the prism
    int face = -1;            // that it is swept from, in the order of TopExp::MapShapes
};
// Together the pieces are exactly the space passed: a point that the part passes lies in the
// part, or ahead of a boundary face that looks along the move. Faces that look back would only
// sweep the same space again.
// Curved faces must not be filtered using sampled normals, unless they were cut at their
// outline, which leaves each piece looking one way.
std::vector<SweptPiece> swept_pieces(const TopoDS_Shape& part, const gp_Vec& displacement) {
    // A prism adds its curves to the edges it is swept from: sweep a copy, not the open part.
    const TopoDS_Shape shape = BRepBuilderAPI_Copy(part).Shape();
    BRepClass3d_SolidClassifier outside(shape);
    outside.PerformInfinitePoint(Precision::Confusion());
    if (outside.State() != TopAbs_OUT) throw std::runtime_error("moving_part_inside_out");
    std::vector<SweptPiece> pieces(1);
    pieces[0].solid = shape;
    pieces[0].box = material_bounds(shape);
    const gp_Dir d(displacement);
    // The faces of an invalid solid can point the wrong way. Sweep them all then.
    const bool oriented = BRepCheck_Analyzer(shape).IsValid();
    gp_Trsf there;
    there.SetTranslation(displacement);
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(shape, TopAbs_FACE, faces);
    const auto add = [&](const TopoDS_Face& face, const std::vector<FacePoint>& points, int of) {
        SweptPiece piece;
        piece.face = of;
        const auto refuse = [&](std::string reason) {
            piece.solid.Nullify();
            piece.reason = std::move(reason);
            piece.within.clear();
            piece.box = Bnd_Box();
            BRepBndLib::Add(face, piece.box, Standard_False);
            piece.box.Add(piece.box.Transformed(there));
        };
        try {
            BRepPrimAPI_MakePrism prism(face, displacement, Standard_False, Standard_True);
            if (!prism.IsDone() || prism.Shape().IsNull()) refuse("face_prism_failed");
            else if (!has_solid(prism.Shape())) refuse("face_prism_not_solid");
            else if (!BRepCheck_Analyzer(prism.Shape()).IsValid()) refuse("face_prism_invalid");
            else {
                piece.solid = prism.Shape();
                GProp_GProps mass;
                BRepGProp::VolumeProperties(piece.solid, mass);
                if (mass.Mass() < 0) piece.solid.Reverse();
                BRepBndLib::Add(piece.solid, piece.box, Standard_False);
                for (const FacePoint& point : points)
                    for (const double t : {0.1, 0.5, 0.9})
                        piece.within.push_back(point.at.Translated(displacement * t));
                // A prism that folds over itself can pass as valid, and then holds the wrong space.
                BRepClass3d_SolidClassifier inside(piece.solid);
                inside.PerformInfinitePoint(Precision::Confusion());
                bool whole = inside.State() == TopAbs_OUT && std::abs(mass.Mass()) > 0;
                for (const gp_Pnt& p : piece.within) {
                    if (!whole) break;
                    inside.Perform(p, Precision::Confusion());
                    whole = inside.State() != TopAbs_OUT;
                }
                if (!whole) refuse("face_prism_folded");
            }
        } catch (const Standard_Failure& e) { refuse(error_message(e)); }
        pieces.push_back(std::move(piece));
    };
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face face = TopoDS::Face(it.Current());
        const BRepAdaptor_Surface surface(face);
        if (slides(surface, displacement)) continue;
        const auto outline = outline_planes(surface, d);
        for (const TopoDS_Face& piece_face : cut_face(face, outline.value_or(std::vector<gp_Pln>()))) {
            const auto points = face_points(piece_face, d);
            if (oriented && outline && !points.empty() &&
                std::max_element(points.begin(), points.end(), [](const auto& a, const auto& b) {
                    return std::abs(a.forward) < std::abs(b.forward); })->forward < 0) continue;
            add(piece_face, points, faces.FindIndex(face) - 1);
        }
    }
    return pieces;
}
struct Overlap { double volume = 0; bool minimum = false; };  // minimum: it may be larger
// The overlaps with some pieces are not known. The others are within the limit together.
struct Undecided : std::runtime_error {
    Undecided(const std::string& reason, std::vector<int> open) : std::runtime_error(reason), pieces(std::move(open)) {}
    std::vector<int> pieces;  // the face of each one
};
// The overlap of a member with a move. Joining all pieces into one solid first is slow, and the
// kernel often fails at it, but the verdict does not need that: nothing is in the way when the
// overlaps with the pieces add up to no more than the limit, and something is when one of them
// alone exceeds it. `measure` joins just the overlaps, for the exact volume.
Overlap piecewise_overlap(const std::vector<SweptPiece>& pieces, const TopoDS_Shape& member,
                          const Bnd_Box& box, double limit, bool measure) {
    std::vector<TopoDS_Shape> shared;
    std::string unknown;
    std::vector<int> open;
    bool failed = false;
    double most = 0, sum = 0;
    std::optional<BRepClass3d_SolidClassifier> inside;
    const bool bounded = !box.IsVoid() && !box.IsWhole();
    for (const SweptPiece& piece : pieces) {
        if (bounded && !piece.box.IsVoid() && piece.box.IsOut(box)) continue;
        const auto leave_open = [&](std::string reason) { unknown = std::move(reason); open.push_back(piece.face); };
        if (piece.solid.IsNull()) { leave_open(piece.reason); continue; }
        TopoDS_Shape common;
        double v = 0;
        try {
            common = ::geom::common(piece.solid, member);
            if (common.IsNull()) { leave_open("common_failed"); continue; }
            v = volume(common);
        } catch (const Standard_Failure& e) { leave_open(error_message(e)); failed = true; continue; }
          catch (const std::runtime_error& e) { leave_open(e.what()); failed = true; continue; }
        if (v <= 0) {  // an empty overlap can also be a silent failure
            if (!inside) inside.emplace(member);
            for (const gp_Pnt& p : piece.within) {
                if (bounded && box.IsOut(p)) continue;
                inside->Perform(p, 0.01);
                if (inside->State() == TopAbs_IN) { leave_open("common_incomplete"); break; }
            }
            continue;
        }
        shared.push_back(common);
        most = std::max(most, v);
        sum += v;
        if (most > limit && !measure && !failed) return {most, true};
    }
    if (failed || (most <= limit && !open.empty())) {
        if (sum > limit) throw std::runtime_error(unknown);
        throw Undecided(unknown, std::move(open));
    }
    if (sum <= limit || shared.size() == 1) return {sum, !unknown.empty()};
    try {
        TopoDS_Shape joined = shared.front();
        // An overlap shares faces with the open parts: ::geom::fuse leaves them as they are.
        for (std::size_t k = 1; k < shared.size(); ++k) joined = ::geom::fuse(joined, shared[k]);
        const double v = joined.IsNull() || !BRepCheck_Analyzer(joined).IsValid() ? 0 : volume(joined);
        if (v >= most * (1 - 1e-6) && v <= sum * (1 + 1e-6)) return {v, !unknown.empty()};
    } catch (const Standard_Failure&) {
    } catch (const std::runtime_error&) {
    }
    if (most <= limit) throw std::runtime_error("overlap_fuse_failed");
    return {most, true};
}
// Meshes of the members, made when a move needs them.
struct Meshes {
    explicit Meshes(const std::vector<Member>& input) : members(input), made(input.size()) {}
    struct Made { bool tried = false; std::unique_ptr<BoundedMesh> mesh; };
    const std::vector<Member>& members;
    std::vector<std::array<Made, 2>> made;

    const BoundedMesh* of(std::size_t member, std::size_t fine) {
        Made& m = made[member][fine];
        if (std::exchange(m.tried, true)) return m.mesh.get();
        try {
            const TopoDS_Shape& shape = members[member].shape;
            double deflection = 0;
            if (fine) {
                // The box of a shape with free-form faces can be far too large; its mesh is not.
                const BoundedMesh* coarse = of(member, 0);
                if (!coarse) return nullptr;
                deflection = 1e-4 * coarse->size();
            } else {
                Bnd_Box box;
                BRepBndLib::Add(shape, box, Standard_False);
                if (box.IsVoid() || box.IsOpen()) return nullptr;
                deflection = 1e-3 * std::sqrt(box.SquareExtent());
            }
            m.mesh = std::make_unique<BoundedMesh>(shape, deflection);
        } catch (const Standard_Failure&) {
        } catch (const std::runtime_error&) {
        }
        return m.mesh.get();
    }
};
// A move of one member. Coarse meshes prove most answers without a Boolean. What is too close for
// them is left to the pieces that the move passes, seen from the start, and from the end where that
// fails: the way back passes the same space, but is made from other faces. Fine meshes get the
// pieces that the kernel cannot build or intersect.
struct Move {
    std::size_t moving;
    Meshes& meshes;
    gp_Vec displacement;
    std::optional<std::vector<SweptPiece>> there, back;

    Overlap overlap(std::size_t member, const Bnd_Box& box, double limit, bool measure) {
        const TopoDS_Shape &part = meshes.members[moving].shape, &other = meshes.members[member].shape;
        if (!has_solid(part)) throw std::runtime_error("missing_solid");
        const auto misses = [&](const SweptParts& parts, std::size_t fine) {
            const BoundedMesh *a = meshes.of(moving, fine), *b = a ? meshes.of(member, fine) : nullptr;
            return a && b && sweep_misses(*a, parts, displacement, *b);
        };
        const auto hits = [&](std::size_t fine) {
            const BoundedMesh *a = meshes.of(moving, fine), *b = a ? meshes.of(member, fine) : nullptr;
            return a && b ? sweep_hits(*a, displacement, *b, limit) : 0;
        };
        if (misses(swept_parts(nullptr), 0)) return {};
        const double least = hits(0);
        if (least > 0 && !measure) return {least, true};
        const auto at_least = [&](const Overlap& found) { return found.volume < least ? Overlap{least, true} : found; };
        std::vector<SweptParts> open;
        try {
            if (!there) there = swept_pieces(part, displacement);
            return at_least(piecewise_overlap(*there, other, box, limit, measure));
        } catch (const Undecided& e) { open.push_back(swept_parts(&e.pieces));
        } catch (const Standard_Failure&) { open.push_back(swept_parts(nullptr));
        } catch (const std::runtime_error&) { open.push_back(swept_parts(nullptr));
        }
        if (misses(open.back(), 0)) return {};
        std::exception_ptr failure;
        try {
            if (!back) {
                gp_Trsf end;
                end.SetTranslation(displacement);
                back = swept_pieces(BRepBuilderAPI_Transform(part, end, true).Shape(), displacement.Reversed());
            }
            return at_least(piecewise_overlap(*back, other, box, limit, measure));
        } catch (const Undecided& e) {
            failure = std::current_exception();
            // The part itself is then the one at the end of the way, which swept_parts does not mean.
            if (std::find(e.pieces.begin(), e.pieces.end(), -1) == e.pieces.end()) open.push_back(swept_parts(&e.pieces));
        } catch (const Standard_Failure&) { failure = std::current_exception();
        } catch (const std::runtime_error&) { failure = std::current_exception();
        }
        if (least > 0) return {least, true};
        if (open.size() > 1 && misses(open.back(), 0)) return {};
        for (const SweptParts& parts : open) if (misses(parts, 1)) return {};
        if (const double found = hits(1); found > 0) return {found, true};
        std::rethrow_exception(failure);
    }
private:
    // The parts of the sweep that these pieces are made from, or all of them.
    SweptParts swept_parts(const std::vector<int>* pieces) const {
        TopTools_IndexedMapOfShape faces;
        TopExp::MapShapes(meshes.members[moving].shape, TopAbs_FACE, faces);
        SweptParts parts{!pieces, std::vector<bool>(faces.Extent(), false)};
        if (pieces) for (const int f : *pieces) {
            if (f < 0) parts.start = true;
            else parts.faces[f] = true;
        }
        else for (int f = 0; f < faces.Extent(); ++f)
            parts.faces[f] = !slides(BRepAdaptor_Surface(TopoDS::Face(faces(f + 1)), Standard_False), displacement);
        return parts;
    }
};
const Member& find_member(const std::vector<Member>& members, const std::string& id) {
    for (const auto& m : members) if (m.id == id) return m;
    throw std::invalid_argument("unknown component: " + id);
}
TopoDS_Shape make_envelope(const json& spec) {
    require(spec.is_object(), "envelope must be an object");
    const int types = int(spec.contains("box")) + int(spec.contains("cylinder")) + int(spec.contains("frustum"));
    require(types == 1, "envelope must have exactly one of box, cylinder or frustum");
    if (spec.contains("box")) {
        const auto& b = spec.at("box");
        require(b.is_object() && b.contains("min") && b.contains("max"), "box requires min and max");
        const gp_Pnt lo = point3(b.at("min"), "min"), hi = point3(b.at("max"), "max");
        require(hi.X() > lo.X() && hi.Y() > lo.Y() && hi.Z() > lo.Z(), "box max must exceed min on each axis");
        return BRepPrimAPI_MakeBox(lo, hi).Shape();
    }
    const bool cylinder = spec.contains("cylinder");
    const auto& s = spec.at(cylinder ? "cylinder" : "frustum");
    require(s.is_object() && s.contains("origin") && s.contains("axis") && s.contains("length"), "envelope requires origin, axis and length");
    const gp_Ax2 ax(point3(s.at("origin"), "origin"), direction(s.at("axis"), "axis"));
    const double length = positive(s.at("length"), "length");
    if (cylinder) {
        require(s.contains("radius"), "cylinder requires radius");
        return BRepPrimAPI_MakeCylinder(ax, positive(s.at("radius"), "radius"), length).Shape();
    }
    require(s.contains("r0") && s.contains("r1"), "frustum requires r0 and r1");
    const double r0 = number(s.at("r0"), "r0"), r1 = number(s.at("r1"), "r1");
    require(r0 >= 0 && r1 >= 0 && (r0 > 0 || r1 > 0), "frustum radii must be nonnegative and not both zero");
    if (r0 == r1) return BRepPrimAPI_MakeCylinder(ax, r0, length).Shape();
    return BRepPrimAPI_MakeCone(ax, r0, r1, length).Shape();
}
}  // namespace

json removal_report(const std::vector<Member>& members, const json& params) {
    require(params.is_object(), "params must be an object");
    require(members.size() <= 256, "at most 256 members supported");
    require(params.contains("queries") && params["queries"].is_array() && !params["queries"].empty() && params["queries"].size() <= 32, "queries must contain 1 to 32 entries");
    const auto ignore = ignored(params, members);
    const double limit = threshold(params);
    require(!params.contains("stop_at_first_hit") || params["stop_at_first_hit"].is_boolean(), "stop_at_first_hit must be boolean");
    const bool stop = params.value("stop_at_first_hit", true);
    require(!params.contains("measure_overlap") || params["measure_overlap"].is_boolean(), "measure_overlap must be boolean");
    const bool measure = params.value("measure_overlap", true);
    OverlapChecks checks(members);
    Meshes meshes(members);
    json results = json::array();
    bool complete = true;
    for (const auto& q : params["queries"]) {
        require(q.is_object() && q.contains("component") && q["component"].is_string(), "query requires component ID");
        const auto& moving = find_member(members, q["component"].get<std::string>());
        require(q.contains("directions") && q["directions"].is_array() && !q["directions"].empty() && q["directions"].size() <= 16, "directions must contain 1 to 16 vectors");
        require(q.contains("distance_mm") || params.contains("distance_mm"), "distance_mm is required");
        const double distance = positive(q.contains("distance_mm") ? q["distance_mm"] : params["distance_mm"], "distance_mm");
        for (const auto& dir_json : q["directions"]) {
            const gp_Dir dir = direction(dir_json, "direction");
            json row = {{"component", moving.id}, {"name", moving.name}, {"direction", {dir.X(), dir.Y(), dir.Z()}}, {"distance_mm", distance}, {"blockers", json::array()}, {"failed", json::array()}};
            Move move{static_cast<std::size_t>(&moving - members.data()), meshes, gp_Vec(dir) * distance, {}, {}};
            if (!has_solid(moving.shape))
                row["failed"].push_back({{"component", moving.id}, {"reason", "missing_solid"}});
            else for (std::size_t i = 0; i < members.size(); ++i) {
                const auto& other = members[i];
                if (other.id == moving.id || ignore.count(other.id)) continue;
                try {
                    // Void means put off until a second look. A move has many pieces: look now.
                    checks.box_of(i);
                    const Overlap found = move.overlap(i, checks.box_of(i), limit, measure);
                    if (found.volume > limit) {
                        json blocker = {{"component", other.id}, {"name", other.name}, {"overlap_mm3", found.volume}};
                        if (found.minimum) blocker["overlap_is_minimum"] = true;
                        row["blockers"].push_back(std::move(blocker));
                        if (stop) { row["stopped_at_first_hit"] = true; break; }
                    }
                } catch (const Standard_Failure& e) { row["failed"].push_back({{"component", other.id}, {"reason", error_message(e)}}); }
                  catch (const std::exception& e) { row["failed"].push_back({{"component", other.id}, {"reason", e.what()}}); }
            }
            if (!row["failed"].empty()) complete = false;
            if (!row["blockers"].empty()) row["clear"] = false;
            else if (!row["failed"].empty()) row["clear"] = nullptr;
            else row["clear"] = true;
            row["status"] = row["failed"].empty() ? "evaluated" : "not_evaluated";
            results.push_back(std::move(row));
        }
    }
    return {{"ok", complete}, {"complete", complete}, {"min_overlap_mm3", limit},
            {"assumptions", {"Translation only; initial overlap counts as obstruction.",
                             "Only overlap volume above the threshold is a hit."}},
            {"results", std::move(results)}};
}

json envelope_report(const std::vector<Member>& members, const json& params) {
    require(params.is_object(), "params must be an object");
    require(members.size() <= 256, "at most 256 members supported");
    require(params.contains("solids") && params["solids"].is_array() && !params["solids"].empty() && params["solids"].size() <= 64, "solids must contain 1 to 64 envelopes");
    const auto ignore_all = ignored(params, members);
    const double limit = threshold(params);
    OverlapChecks checks(members);
    json results = json::array();
    bool complete = true;
    std::size_t index = 0;
    for (const auto& spec : params["solids"]) {
        require(spec.is_object(), "envelope must be an object");
        require(!spec.contains("id") || spec["id"].is_string(), "envelope id must be a string");
        const auto ignore = ignored(spec, members);
        json row = {{"id", spec.value("id", std::to_string(index++))}, {"hits", json::array()}, {"failed", json::array()}};
        TopoDS_Shape envelope;
        try { envelope = make_envelope(spec); }
        catch (const Standard_Failure& e) { row["failed"].push_back({{"reason", error_message(e)}}); }
        if (envelope.IsNull() && row["failed"].empty()) row["failed"].push_back({{"reason", "envelope_construction_failed"}});
        Bnd_Box bounds;
        if (!envelope.IsNull()) for (std::size_t i = 0; i < members.size(); ++i) {
            const auto& member = members[i];
            if (ignore_all.count(member.id) || ignore.count(member.id)) continue;
            try {
                const double v = checks.overlap(envelope, bounds, i);
                if (v > limit) row["hits"].push_back({{"component", member.id}, {"name", member.name}, {"overlap_mm3", v}});
            } catch (const Standard_Failure& e) { row["failed"].push_back({{"component", member.id}, {"reason", error_message(e)}}); }
              catch (const std::exception& e) { row["failed"].push_back({{"component", member.id}, {"reason", e.what()}}); }
        }
        if (!row["failed"].empty()) complete = false;
        row["status"] = row["failed"].empty() ? "evaluated" : "not_evaluated";
        results.push_back(std::move(row));
    }
    return {{"ok", complete}, {"complete", complete}, {"min_overlap_mm3", limit},
            {"assumptions", {"Only overlap volume above the threshold is a hit."}},
            {"results", std::move(results)}};
}
}  // namespace chudware::geom::clearance
