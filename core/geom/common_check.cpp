#include "geom/common_check.h"

#include "geom/line_volumes.h"
#include "util/thread_pool.h"

#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <GProp_GProps.hxx>
#include <Precision.hxx>
#include <Standard_Failure.hxx>
#include <TopExp_Explorer.hxx>
#include <TopoDS.hxx>

#include <algorithm>
#include <cmath>
#include <memory>
#include <stdexcept>

namespace chudware::geom {
namespace {

constexpr double kInset = 2e-3, kNear = 5e-4;  // mm
constexpr std::size_t kPoints = 6;             // for each body
constexpr std::size_t kLopsided = 4;           // times as many faces as the other body

double volume_of(const TopoDS_Shape& shape) {
    double volume = 0;
    for (TopExp_Explorer it(shape, TopAbs_SOLID); it.More(); it.Next()) {
        GProp_GProps mass;
        BRepGProp::VolumeProperties(it.Current(), mass);
        volume += std::abs(mass.Mass());
    }
    return volume;
}

// A point just inside the body, under `face`.
std::optional<gp_Pnt> point_under(const TopoDS_Face& face) {
    double u0, u1, v0, v1;
    BRepTools::UVBounds(face, u0, u1, v0, v1);
    if (!std::isfinite(u0) || !std::isfinite(u1) || !std::isfinite(v0) || !std::isfinite(v1)) return std::nullopt;
    const BRepAdaptor_Surface surface(face);
    for (const double fu : {0.5, 0.25, 0.75, 0.1, 0.9})
        for (const double fv : {0.5, 0.25, 0.75, 0.1, 0.9}) {
            const gp_Pnt2d uv(u0 + fu * (u1 - u0), v0 + fv * (v1 - v0));
            if (BRepClass_FaceClassifier(face, uv, Precision::Confusion()).State() != TopAbs_IN) continue;
            gp_Pnt p;
            gp_Vec du, dv;
            surface.D1(uv.X(), uv.Y(), p, du, dv);
            gp_Vec normal = du.Crossed(dv);
            if (normal.Magnitude() < 1e-12) continue;
            if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
            return p.Translated(normal.Normalized() * -kInset);
        }
    return std::nullopt;
}

Bnd_Box box_of(const TopoDS_Shape& shape, const std::vector<Bnd_Box>& faces = {}) {
    Bnd_Box box;
    for (const Bnd_Box& face : faces) box.Add(face);
    if (faces.empty()) BRepBndLib::Add(shape, box, Standard_False);
    return box;
}

// Points under up to kPoints faces of `body`, spread over those that come near `other`.
std::vector<gp_Pnt> points_under(const TopoDS_Shape& body, const std::vector<Bnd_Box>& boxes, const Bnd_Box& other) {
    std::vector<TopoDS_Face> faces;
    std::size_t k = 0;
    for (TopExp_Explorer it(body, TopAbs_FACE); it.More(); it.Next(), ++k)
        if (!(k < boxes.size() ? boxes[k] : box_of(it.Current())).IsOut(other)) faces.push_back(TopoDS::Face(it.Current()));
    std::vector<gp_Pnt> points;
    const std::size_t count = std::min(kPoints, faces.size());
    for (std::size_t i = 0; i < count; ++i)
        if (const auto p = point_under(faces[i * faces.size() / count]); p && !other.IsOut(*p)) points.push_back(*p);
    return points;
}

// Whether a point that lies inside both bodies is missing from their Common, or still there
// after a Cut.
enum class Result { common, cut };
bool point_is_wrong(const TopoDS_Shape& a, const TopoDS_Shape& b, const TopoDS_Shape& result, Result kind,
                    const std::vector<Bnd_Box>& faces_a = {}, const std::vector<Bnd_Box>& faces_b = {}) {
    struct Piece {
        TopoDS_Shape solid;
        Bnd_Box box;
        std::unique_ptr<BRepClass3d_SolidClassifier> inside;
    };
    std::vector<Piece> pieces;
    bool loaded = false;
    const auto wrong = [&](const TopoDS_Shape& body, const std::vector<Bnd_Box>& boxes, const TopoDS_Shape& other,
                             const std::vector<Bnd_Box>& other_boxes) {
        const auto points = points_under(body, boxes, box_of(other, other_boxes));
        if (points.empty()) return false;
        BRepClass3d_SolidClassifier inside(other);
        for (const gp_Pnt& p : points) {
            inside.Perform(p, kNear);
            if (inside.State() != TopAbs_IN) continue;
            if (!loaded)
                for (TopExp_Explorer it(result, TopAbs_SOLID); it.More(); it.Next())
                    pieces.push_back({it.Current(), box_of(it.Current()), {}});
            loaded = true;
            const bool held = std::any_of(pieces.begin(), pieces.end(), [&](Piece& piece) {
                if (piece.box.IsOut(p)) return false;
                if (!piece.inside) piece.inside = std::make_unique<BRepClass3d_SolidClassifier>(piece.solid);
                piece.inside->Perform(p, kNear);
                return kind == Result::common ? piece.inside->State() != TopAbs_OUT
                                              : piece.inside->State() == TopAbs_IN;
            });
            if (held != (kind == Result::common)) return true;
        }
        return false;
    };
    // The points of a plate with many holes in one of its screws take a small part of the time
    // that the points of the screw in the plate take. Copies of a part are tested both ways.
    const auto face_count = [](const TopoDS_Shape& shape) {
        std::size_t count = 0;
        for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) ++count;
        return count;
    };
    const std::size_t count_a = face_count(a), count_b = face_count(b);
    return (count_b <= kLopsided * count_a && wrong(a, faces_a, b, faces_b)) ||
           (count_a <= kLopsided * count_b && wrong(b, faces_b, a, faces_a));
}

// The shared volume, when it is surely not `given`.
std::optional<double> volume_unlike(const TopoDS_Shape& a, const TopoDS_Shape& b, double given,
                                    LineMeshes* meshes = nullptr) {
    const double volume_a = volume_of(a), volume_b = volume_of(b);
    const bool parallel = !chudware::pool::in_forked_child();
    const auto fits = [&](const PairLines& lines) {
        return lines.bad <= 0.005 && std::abs(lines.volume_a - volume_a) <= 0.01 * volume_a &&
               std::abs(lines.volume_b - volume_b) <= 0.01 * volume_b;
    };
    for (const double deflection : {5e-4, 1e-4, 1e-5}) {
        const PairLines lines = pair_lines(a, b, 300, deflection, parallel, meshes);
        if (!fits(lines)) return std::nullopt;
        const double off = std::abs(lines.common - given);
        if (off <= 0.003 * std::max(lines.common, given)) return std::nullopt;
        // A finer mesh can tell. Flat faces have no mesh error, only rounding.
        if (off <= std::max(3 * lines.error, 1e-6 * std::min(volume_a, volume_b))) continue;
        const PairLines fine = pair_lines(a, b, 1000, std::min(deflection, 1e-4), parallel, meshes);
        if (!fits(fine)) return std::nullopt;
        return std::min({fine.common, volume_a, volume_b});
    }
    return std::nullopt;
}

template <class Work>
auto quietly(Work work) -> decltype(work()) {
    try {
        return work();
    } catch (const Standard_Failure&) {
    } catch (const std::runtime_error&) {
    }
    return {};
}

}  // namespace

std::optional<double> corrected_common_volume(const TopoDS_Shape& a, const TopoDS_Shape& b, const TopoDS_Shape& common,
                                              const std::vector<Bnd_Box>& faces_a, const std::vector<Bnd_Box>& faces_b,
                                              LineMeshes* meshes) {
    return quietly([&]() -> std::optional<double> {
        if (!point_is_wrong(a, b, common, Result::common, faces_a, faces_b)) return std::nullopt;
        return volume_unlike(a, b, volume_of(common), meshes);
    });
}

bool cut_left_material(const TopoDS_Shape& a, const TopoDS_Shape& b, const TopoDS_Shape& result) {
    return quietly([&]() -> std::optional<double> {
        if (!point_is_wrong(a, b, result, Result::cut)) return std::nullopt;
        return volume_unlike(a, b, std::max(0.0, volume_of(a) - volume_of(result)));
    }).has_value();
}

std::optional<double> shared_volume_by_lines(const TopoDS_Shape& a, const TopoDS_Shape& b,
                                             LineMeshes* meshes) {
    return quietly([&] { return volume_unlike(a, b, 0.0, meshes); });
}

}  // namespace chudware::geom
