#include "doc/drawing_hide.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <Geom2d_Curve.hxx>
#include <HLRBRep_Data.hxx>
#include <HLRBRep_EdgeData.hxx>
#include <HLRBRep_ShapeBounds.hxx>
#include <HLRTopoBRep_OutLiner.hxx>
#include <IntCurvesFace_Intersector.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>
#include <Standard_Failure.hxx>
#include <TopExp.hxx>
#include <TopExp_Explorer.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <gp_Lin.hxx>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "util/thread_pool.h"

namespace chudware::doc {
namespace {

constexpr int kSamplesAcross = 3000;   // samples of a line as long as the view
constexpr double kNearby = 10.0;       // how steep a groove's wall can rise beside a line in it

// The triangles seen along the view direction. Every ray runs that way, so a ray only
// concerns the triangles that cover its point of the view plane.
class Occluders {
public:
    Occluders(const HidingMesh& mesh, const gp_Ax2& view)
        : origin_(view.Location()), x_(view.XDirection()),
          y_(view.YDirection()), z_(view.Direction()) {
        double low[2] = {1e300, 1e300}, high[2] = {-1e300, -1e300};
        for (const HidingMesh::Triangle& t : mesh.triangles) {
            Flat flat;
            flat.piece = t.piece;
            flat.face = t.face;
            flat.overlap = 2.0 * mesh.pieces[static_cast<std::size_t>(t.piece)].deflection;
            coarsest_ = std::max(coarsest_, flat.overlap);
            flat.top = -1e300;
            for (int k = 0; k < 3; ++k) {
                flat.p[k] = to_view(t.corners[k]);
                flat.top = std::max(flat.top, flat.p[k][2]);
                for (int a = 0; a < 2; ++a) {
                    low[a] = std::min(low[a], flat.p[k][a]);
                    high[a] = std::max(high[a], flat.p[k][a]);
                }
            }
            flat.area = (flat.p[1][0] - flat.p[0][0]) * (flat.p[2][1] - flat.p[0][1]) -
                        (flat.p[2][0] - flat.p[0][0]) * (flat.p[1][1] - flat.p[0][1]);
            if (std::abs(flat.area) > 1e-12) flat_.push_back(flat);  // else seen edge-on
        }
        if (flat_.empty()) return;
        // The nearest triangles first, so a hidden point is settled by the first few.
        std::sort(flat_.begin(), flat_.end(),
                  [](const Flat& a, const Flat& b) { return a.top > b.top; });
        size_ = std::max({high[0] - low[0], high[1] - low[1], 1e-6});
        low_[0] = low[0];
        low_[1] = low[1];
        cells_ = std::clamp(static_cast<int>(std::sqrt(double(flat_.size()))), 1, 1024);
        grid_.resize(static_cast<std::size_t>(cells_) * cells_);
        for (std::size_t i = 0; i < flat_.size(); ++i) {
            const auto& p = flat_[i].p;
            const int x0 = cell(0, std::min({p[0][0], p[1][0], p[2][0]}));
            const int x1 = cell(0, std::max({p[0][0], p[1][0], p[2][0]}));
            const int y0 = cell(1, std::min({p[0][1], p[1][1], p[2][1]}));
            const int y1 = cell(1, std::max({p[0][1], p[1][1], p[2][1]}));
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                    grid_[static_cast<std::size_t>(y) * cells_ + x].push_back(int(i));
        }
    }

    double size() const { return size_; }
    double coarsest() const { return coarsest_; }  // how far off two of the meshes can be, together
    const gp_Dir& toward_viewer() const { return z_; }

    // Whether something lies between the viewer and `point`, which is just outside the surface
    // of `piece`, clear of the facets that stand off it.
    bool hides(const gp_Pnt& point, int piece) const {
        if (flat_.empty()) return false;
        const std::array<double, 3> q = to_view(point);
        for (int a = 0; a < 2; ++a)
            if (q[a] < low_[a] || q[a] > low_[a] + size_) return false;
        // The meshes of two solids in contact can overlap by their deflection.
        const double from_own = q[2] + 1e-3;
        for (const int i : grid_[static_cast<std::size_t>(cell(1, q[1])) * cells_ + cell(0, q[0])]) {
            const Flat& t = flat_[static_cast<std::size_t>(i)];
            if (t.top <= from_own) return false;
            const bool own = t.piece == piece;
            double weight[3];
            bool inside = true;
            for (int k = 0; k < 3 && inside; ++k) {
                const auto& a = t.p[(k + 1) % 3];
                const auto& b = t.p[(k + 2) % 3];
                weight[k] = ((a[0] - q[0]) * (b[1] - q[1]) - (b[0] - q[0]) * (a[1] - q[1])) / t.area;
                inside = weight[k] >= -1e-9;
            }
            if (inside && weight[0] * t.p[0][2] + weight[1] * t.p[1][2] + weight[2] * t.p[2][2] >
                              (own ? from_own : q[2] + t.overlap))
                return true;
        }
        return false;
    }

    // Whether nothing well above `point` hides it, and the view is open within `reach` beside it.
    bool opens_beside(const gp_Pnt& point, int piece, double reach) const {
        if (hides(point.Translated(gp_Vec(z_) * (kNearby * reach)), piece)) return false;
        for (int k = 0; k < 8; ++k) {
            const double angle = k * M_PI / 4.0;
            if (!hides(point.Translated((gp_Vec(x_) * std::cos(angle) + gp_Vec(y_) * std::sin(angle)) *
                                        reach), piece))
                return true;
        }
        return false;
    }

    // The faces with a triangle above `point` or within `reach` of being above it, up to the
    // height of a wall beside a groove, or all the way to the viewer.
    std::vector<int> faces_above(const gp_Pnt& point, double reach, bool to_viewer) const {
        std::vector<int> faces;
        if (flat_.empty()) return faces;
        const std::array<double, 3> q = to_view(point);
        for (int y = cell(1, q[1] - reach); y <= cell(1, q[1] + reach); ++y)
            for (int x = cell(0, q[0] - reach); x <= cell(0, q[0] + reach); ++x)
                for (const int i : grid_[static_cast<std::size_t>(y) * cells_ + x]) {
                    const Flat& t = flat_[static_cast<std::size_t>(i)];
                    if (t.top <= q[2] - reach) break;
                    bool beside = !to_viewer && std::min({t.p[0][2], t.p[1][2], t.p[2][2]}) >
                                                    q[2] + 2.0 * kNearby * reach;
                    for (int a = 0; a < 2 && !beside; ++a)
                        beside = std::min({t.p[0][a], t.p[1][a], t.p[2][a]}) > q[a] + reach ||
                                 std::max({t.p[0][a], t.p[1][a], t.p[2][a]}) < q[a] - reach;
                    if (!beside) faces.push_back(t.face);
                }
        std::sort(faces.begin(), faces.end());
        faces.erase(std::unique(faces.begin(), faces.end()), faces.end());
        return faces;
    }

private:
    struct Flat {
        std::array<std::array<double, 3>, 3> p;  // across, up, toward the viewer
        double area;                             // doubled; positive seen from the front
        double top;
        double overlap;                          // of its mesh with that of a solid it touches
        int piece, face;
    };
    std::array<double, 3> to_view(const gp_Pnt& p) const {
        const gp_Vec v(origin_, p);
        return {v.Dot(gp_Vec(x_)), v.Dot(gp_Vec(y_)), v.Dot(gp_Vec(z_))};
    }
    int cell(int axis, double value) const {
        return std::clamp(static_cast<int>((value - low_[axis]) / size_ * cells_), 0, cells_ - 1);
    }

    gp_Pnt origin_;
    gp_Dir x_, y_, z_;
    std::vector<Flat> flat_;
    std::vector<std::vector<int>> grid_;
    double low_[2] = {0, 0}, size_ = 1.0, coarsest_ = 0.0;
    int cells_ = 1;
};

// The exact faces, for the few points where the facets are too coarse to tell.
class ExactFaces {
public:
    explicit ExactFaces(const std::vector<TopoDS_Face>& faces) : faces_(faces), rays_(faces.size()) {}

    // Whether one of `candidates` lies between the viewer and `point`.
    bool hide(const gp_Pnt& point, const gp_Dir& toward_viewer, const std::vector<int>& candidates,
              double from, double up_to) const {
        for (const int i : candidates) {
            Rays& rays = rays_[static_cast<std::size_t>(i)];
            std::unique_ptr<IntCurvesFace_Intersector> ray;
            {
                const std::lock_guard<std::mutex> lock(rays.mutex);
                if (!rays.idle.empty()) {
                    ray = std::move(rays.idle.back());
                    rays.idle.pop_back();
                }
            }
            if (!ray)
                ray = std::make_unique<IntCurvesFace_Intersector>(
                    faces_[static_cast<std::size_t>(i)], 1e-7);
            ray->Perform(gp_Lin(point, toward_viewer), from, up_to);
            const bool hit = ray->IsDone() && ray->NbPnt() > 0;
            {
                const std::lock_guard<std::mutex> lock(rays.mutex);
                rays.idle.push_back(std::move(ray));
            }
            if (hit) return true;
        }
        return false;
    }

private:
    struct Rays {  // an intersector keeps its last result, so each thread takes its own
        std::mutex mutex;
        std::vector<std::unique_ptr<IntCurvesFace_Intersector>> idle;
    };
    const std::vector<TopoDS_Face>& faces_;
    mutable std::vector<Rays> rays_;
};

// A line of the view on one of the faces it belongs to.
struct LineOnFace {
    TopoDS_Edge edge;  // as the face, taken forward, uses it
    TopoDS_Face face;
    int piece;
};

// Tells whether points of one line can be seen.
class LineSight {
public:
    LineSight(const TopoDS_Edge& edge, const std::vector<LineOnFace>& uses,
              const std::vector<HidingMesh::Piece>& pieces, const Occluders& occluders,
              const ExactFaces& exact)
        : curve_(edge), occluders_(occluders), exact_(exact) {
        for (const LineOnFace& use : uses) {
            Side side{BRepAdaptor_Surface(use.face, Standard_False), nullptr, use.edge.Orientation() == TopAbs_INTERNAL,
                      use.face.Orientation() == TopAbs_REVERSED,
                      use.edge.Orientation() == TopAbs_REVERSED, use.piece,
                      pieces[static_cast<std::size_t>(use.piece)].solid,
                      2.0 * pieces[static_cast<std::size_t>(use.piece)].deflection};
            double first, last;
            side.pcurve = BRep_Tool::CurveOnSurface(use.edge, use.face, first, last);
            if (!side.pcurve.IsNull()) sides_.push_back(std::move(side));
        }
    }

    const BRepAdaptor_Curve& curve() const { return curve_; }

    // The facets are asked from a small distance off the line, clear of its own ones. Where
    // that alone may hide it, as in a groove that narrows to nothing, the exact faces decide
    // from much nearer.
    bool visible(double u) const {
        if (seen_from(u, Look::Facets)) return true;
        if (sides_.empty()) return false;
        const Side& side = sides_.front();
        return occluders_.opens_beside(curve_.Value(u), side.piece, 1.5 * side.clear) &&
               seen_from(u, Look::ExactNearby);
    }

    // The same from the exact faces alone, which is slow.
    bool visible_exactly(double u) const { return seen_from(u, Look::Exact); }

private:
    // What is asked whether it hides a point, and how far off the line that point is.
    enum class Look { Facets, ExactNearby, Exact };
    static double distance(Look look) { return look == Look::Facets ? 1.0 : look == Look::Exact ? 0.005 : 0.05; }

    struct Side {
        BRepAdaptor_Surface surface;
        Handle(Geom2d_Curve) pcurve;
        bool inside;  // a silhouette: the line runs inside the face, not along its border
        bool reversed, edge_reversed;
        int piece;
        bool solid;
        double clear;  // how far to keep from the surface, whose facets stand off it
    };

    // Whether something hides `point`, which is off the line as `look` asks.
    bool hides(const gp_Pnt& point, const Side& side, Look look) const {
        if (look == Look::Facets) return occluders_.hides(point, side.piece);
        const bool all = look == Look::Exact;
        return exact_.hide(point, occluders_.toward_viewer(),
                           occluders_.faces_above(point, all ? occluders_.coarsest() : side.clear, all),
                           distance(look) * side.clear, all ? 1e100 : 2.0 * kNearby * side.clear);
    }

    // An edge is seen where a face beside it that is turned to the viewer is seen; a
    // silhouette where the space just outside its surface is. The foot of a wall seen
    // edge-on falls on the top of that wall, which is drawn instead.
    bool seen_from(double u, Look look) const {
        const double near_by = distance(look);
        gp_Pnt point;
        gp_Vec tangent;
        curve_.D1(u, point, tangent);
        if (sides_.empty()) return !occluders_.hides(point, -1);
        const gp_Vec toward(occluders_.toward_viewer());
        bool seen = false;
        struct Beside {
            const Side* side;
            gp_Vec into, normal;  // unit: into the face, and out of the body
            gp_Pnt point;         // on the face, just beside the line
        };
        std::vector<Beside> besides;
        for (const Side& side : sides_) {
            const gp_Pnt2d uv = side.pcurve->Value(u);
            gp_Vec normal = surface_normal(side, uv);
            if (normal.SquareMagnitude() == 0) continue;
            if (side.inside) {
                const gp_Pnt out = point.Translated((side.reversed ? -normal : normal) *
                                                     (near_by * side.clear));
                seen = seen || !hides(out, side, look);
                continue;
            }
            // Into the face, which lies left of its edges.
            gp_Vec into = normal.Crossed(side.edge_reversed ? -tangent : tangent);
            if (into.SquareMagnitude() < 1e-24) continue;
            const double clear = near_by * side.clear;
            into = into.Normalized() * clear;
            gp_Pnt p;
            gp_Vec du, dv;
            side.surface.D1(uv.X(), uv.Y(), p, du, dv);
            const double uu = du.Dot(du), uvd = du.Dot(dv), vv = dv.Dot(dv);
            const double det = uu * vv - uvd * uvd;
            if (det < 1e-24) continue;
            const double a = into.Dot(du), b = into.Dot(dv);
            const gp_Pnt2d beside(uv.X() + (a * vv - b * uvd) / det,
                                  uv.Y() + (b * uu - a * uvd) / det);
            normal = surface_normal(side, beside);
            if (side.reversed) normal.Reverse();
            const double facing = normal.Dot(toward);
            if (std::abs(facing) < 1e-6 && into.Dot(toward) > 1e-3 * clear) return false;
            besides.push_back({&side, into / clear, normal,
                               side.surface.Value(beside.X(), beside.Y())});
        }
        // Off either face of an inner corner sharper than a right angle lies the other one:
        // look from the middle of the opening too, clear of both. (Not only from there: the
        // sides of a knife edge can cross near its tip and look like such a corner.)
        if (besides.size() == 2 && besides[0].side->solid &&
            besides[0].side->piece == besides[1].side->piece &&
            besides[0].into.Dot(besides[1].normal) > 1e-3) {
            const Side& side = *besides[0].side;
            const gp_Vec middle = besides[0].into + besides[1].into;
            const double half = std::sqrt(0.5 * (1.0 - besides[0].into.Dot(besides[1].into)));
            if (middle.Magnitude() > 1e-3)
                seen = !hides(point.Translated(middle.Normalized() *
                                               (near_by * side.clear / std::max(half, 0.1))),
                              side, look);
        }
        for (const Beside& at : besides) {
            const double facing = at.normal.Dot(toward);
            if (at.side->solid ? facing < 1e-6 : std::abs(facing) < 1e-6) continue;
            seen = seen || !hides(at.point.Translated(at.normal * (near_by * at.side->clear)),
                                  *at.side, look);
        }
        return seen;
    }

    static gp_Vec surface_normal(const Side& side, const gp_Pnt2d& uv) {
        gp_Pnt p;
        gp_Vec du, dv;
        side.surface.D1(uv.X(), uv.Y(), p, du, dv);
        const gp_Vec normal = du.Crossed(dv);
        return normal.SquareMagnitude() < 1e-24 ? gp_Vec() : normal.Normalized();
    }

    BRepAdaptor_Curve curve_;
    std::vector<Side> sides_;
    const Occluders& occluders_;
    const ExactFaces& exact_;
};

void hide_line(const LineSight& sight, HLRAlgo_EdgeStatus& status, const Occluders& occluders) {
    double first, last;
    float first_tolerance, last_tolerance;
    status.Bounds(first, first_tolerance, last, last_tolerance);
    status.Initialize(first, first_tolerance, last, last_tolerance);
    status.ShowAll();
    if (!(last > first)) return;
    double length = 0;
    gp_Pnt before = sight.curve().Value(first);
    constexpr int kChords = 16;
    for (int i = 1; i <= kChords; ++i) {
        const gp_Pnt next = sight.curve().Value(first + (last - first) * i / kChords);
        length += before.Distance(next);
        before = next;
    }
    const int samples =
        std::clamp(static_cast<int>(length / occluders.size() * kSamplesAcross), 5, 2 * kSamplesAcross);
    const double step = (last - first) / samples;
    double start = first;  // of the stretch being followed
    double at = first + 0.5 * step;
    bool seen = sight.visible(at);
    // A line that shows for less than a sample is the meshes disagreeing at its end.
    const auto finish = [&](double end) {
        if (!seen || end - start < step)
            status.Hide(start, first_tolerance, end, last_tolerance, Standard_False, Standard_False);
        start = end;
    };
    // The facets put a crossing within a few hundredths of a millimetre; the exact faces put it
    // where it is. `crossing` is where a stretch that is `seen` ends.
    const double reach = 3.0 * occluders.coarsest() / std::max(length, 1e-9) * (last - first);
    const auto exactly = [&](double crossing) {
        double same = std::max(crossing - reach, first), other = std::min(crossing + reach, last);
        if (sight.visible_exactly(same) != seen || sight.visible_exactly(other) == seen) return crossing;
        for (int halving = 0; halving < 24 && other - same > 1e-9 * (last - first); ++halving) {
            const double middle = 0.5 * (same + other);
            (sight.visible_exactly(middle) == seen ? same : other) = middle;
        }
        return 0.5 * (same + other);
    };
    for (int i = 1; i < samples; ++i) {
        const double next = first + (i + 0.5) * step;
        if (sight.visible(next) != seen) {
            double same = at, other = next;
            for (int halving = 0; halving < 10; ++halving) {
                const double middle = 0.5 * (same + other);
                (sight.visible(middle) == seen ? same : other) = middle;
            }
            finish(exactly(0.5 * (same + other)));
            seen = !seen;
        }
        at = next;
    }
    finish(last);
}

// How many triangle sides of a face's mesh border on nothing: neither on another triangle
// nor on an edge of the face. They surround the holes the mesher left.
int hole_sides(const TopoDS_Face& face, const Handle(Poly_Triangulation)& mesh,
               const TopLoc_Location& at) {
    std::unordered_map<std::uint64_t, int> uses;
    const auto side = [](int a, int b) {
        return static_cast<std::uint64_t>(std::min(a, b)) << 32 | static_cast<std::uint64_t>(std::max(a, b));
    };
    for (int i = 1; i <= mesh->NbTriangles(); ++i) {
        int a, b, c;
        mesh->Triangle(i).Get(a, b, c);
        ++uses[side(a, b)];
        ++uses[side(b, c)];
        ++uses[side(c, a)];
    }
    for (TopExp_Explorer edge(face, TopAbs_EDGE); edge.More(); edge.Next()) {
        const Handle(Poly_PolygonOnTriangulation) border =
            BRep_Tool::PolygonOnTriangulation(TopoDS::Edge(edge.Current()), mesh, at);
        for (int i = 1; !border.IsNull() && i < border->NbNodes(); ++i)
            uses[side(border->Node(i), border->Node(i + 1))] = 2;
    }
    return static_cast<int>(std::count_if(uses.begin(), uses.end(),
                                          [](const auto& use) { return use.second == 1; }));
}

// How many triangles of a freeform face lie far off it. The mesher checks its deflection at a
// few points, which on a coil can all fall a whole turn apart and still agree.
int stray_triangles(const TopoDS_Face& face, const Handle(Poly_Triangulation)& mesh,
                    const TopLoc_Location& at, double deflection) {
    const BRepAdaptor_Surface surface(face, Standard_False);
    if (surface.GetType() < GeomAbs_BezierSurface || !mesh->HasUVNodes()) return 0;
    int stray = 0;
    for (int i = 1; i <= mesh->NbTriangles(); ++i) {
        gp_XYZ centre;
        gp_XY uv;
        for (int k = 1; k <= 3; ++k) {
            const int node = mesh->Triangle(i).Value(k);
            centre += mesh->Node(node).Transformed(at.Transformation()).XYZ() / 3.0;
            uv += mesh->UVNode(node).XY() / 3.0;
        }
        if (surface.Value(uv.X(), uv.Y()).Distance(centre) > 10.0 * deflection) ++stray;
    }
    return stray;
}

// The triangles of a meshed face. At some deflections the mesher leaves a hole in a face,
// strays from it, or makes no triangles at all; such a face is meshed again alone, as no
// neighbour has to fit it.
Handle(Poly_Triangulation) facets(const TopoDS_Face& face, double deflection, TopLoc_Location& at) {
    Handle(Poly_Triangulation) best = BRep_Tool::Triangulation(face, at);
    const auto flaws = [&](const TopoDS_Face& f, const Handle(Poly_Triangulation)& mesh,
                           const TopLoc_Location& l) {
        if (mesh.IsNull() || mesh->NbTriangles() == 0) return INT_MAX;
        return hole_sides(f, mesh, l) + stray_triangles(f, mesh, l, deflection);
    };
    int fewest = flaws(face, best, at);
    // The outline of a flat face may cross itself by microns at a sharp tip, as on some
    // airfoils, and is not meshed; a coarser one steps over that.
    const bool flat = BRepAdaptor_Surface(face, Standard_False).GetType() == GeomAbs_Plane;
    for (const double factor : {0.5, 0.25, flat ? 4.0 : 0.1, flat ? 16.0 : 0.05}) {
        if (fewest == 0) break;
        const TopoDS_Face alone =
            TopoDS::Face(BRepBuilderAPI_Copy(face, Standard_False, Standard_False).Shape());
        BRepMesh_IncrementalMesh(alone, factor * deflection, Standard_False,
                                 std::min(0.35 * factor, 1.5), Standard_True);
        TopLoc_Location place;
        const Handle(Poly_Triangulation) again = BRep_Tool::Triangulation(alone, place);
        const int left = flaws(alone, again, place);
        if (left >= fewest) continue;
        best = again;
        at = place;
        fewest = left;
    }
    return best;
}

}  // namespace

HidingMesh hiding_mesh(const std::vector<TopoDS_Shape>& shapes) {
    HidingMesh mesh;
    // Placed copies of a body share one mesh. The copy keeps the document's shapes, and any
    // mesh they carry, untouched.
    struct Meshed {
        TopoDS_Shape shape;
        double deflection = 0.0;
    };
    std::map<const TopoDS_TShape*, Meshed> meshed;
    for (const TopoDS_Shape& shape : shapes) {
        HidingMesh::Pieces& face_piece = mesh.face_piece.emplace_back();
        if (shape.IsNull()) continue;
        auto& [local, deflection] = meshed[shape.TShape().get()];
        if (local.IsNull()) {
            local = BRepBuilderAPI_Copy(shape.Located(TopLoc_Location()).Oriented(TopAbs_FORWARD),
                                        Standard_False, Standard_False).Shape();
            Bnd_Box box;
            BRepBndLib::Add(local, box, Standard_False);
            const double size = box.IsVoid() ? 1.0 : std::sqrt(box.SquareExtent());
            deflection = std::clamp(size * 2e-4, 0.002, 0.1);
            BRepMesh_IncrementalMesh(local, deflection, Standard_False, 0.35, Standard_True);
        }
        const TopoDS_Shape placed = local.Located(shape.Location()).Oriented(shape.Orientation());
        // Copying keeps the order of the faces, so the two explorers walk in step.
        const double off = deflection;
        const auto add_faces = [&](TopExp_Explorer original, TopExp_Explorer meshed_face, bool solid) {
            if (!original.More()) return;
            const int piece = static_cast<int>(mesh.pieces.size());
            mesh.pieces.push_back({solid, off});
            const std::size_t before = mesh.triangles.size();
            for (; original.More() && meshed_face.More(); original.Next(), meshed_face.Next()) {
                face_piece.Bind(original.Current(), piece);
                const int face = static_cast<int>(mesh.faces.size());
                mesh.faces.push_back(TopoDS::Face(original.Current()));
                TopLoc_Location location;
                const Handle(Poly_Triangulation) faceted =
                    facets(TopoDS::Face(meshed_face.Current()), off, location);
                if (faceted.IsNull()) continue;
                const gp_Trsf& place = location.Transformation();
                const bool flip =
                    (meshed_face.Current().Orientation() == TopAbs_REVERSED) != place.IsNegative();
                for (int i = 1; i <= faceted->NbTriangles(); ++i) {
                    int a, b, c;
                    faceted->Triangle(i).Get(a, b, c);
                    if (flip) std::swap(b, c);
                    mesh.triangles.push_back({{faceted->Node(a).Transformed(place),
                                               faceted->Node(b).Transformed(place),
                                               faceted->Node(c).Transformed(place)}, piece, face});
                }
            }
            if (mesh.triangles.size() == before) mesh.complete = false;
        };
        TopExp_Explorer solid(shape, TopAbs_SOLID), meshed_solid(placed, TopAbs_SOLID);
        for (; solid.More() && meshed_solid.More(); solid.Next(), meshed_solid.Next())
            add_faces(TopExp_Explorer(solid.Current(), TopAbs_FACE),
                      TopExp_Explorer(meshed_solid.Current(), TopAbs_FACE), true);
        add_faces(TopExp_Explorer(shape, TopAbs_FACE, TopAbs_SOLID),
                  TopExp_Explorer(placed, TopAbs_FACE, TopAbs_SOLID), false);
    }
    return mesh;
}

void hide_by_mesh(const Handle(HLRBRep_Algo)& algo, const HidingMesh& mesh, const gp_Ax2& view) {
    const Handle(HLRBRep_Data) data = algo->DataStructure();
    if (data.IsNull()) return;
    const Occluders occluders(mesh, view);
    const ExactFaces exact(mesh.faces);
    struct Line {
        int index;
        TopoDS_Edge edge;
        std::vector<LineOnFace> uses;
    };
    std::vector<Line> lines;
    const int shapes = std::min(algo->NbShapes(), static_cast<int>(mesh.face_piece.size()));
    for (int i = 1; i <= shapes; ++i) {
        int v1, v2, e1, e2, f1, f2;
        algo->ShapeBounds(i).Bounds(v1, v2, e1, e2, f1, f2);
        const Handle(HLRTopoBRep_OutLiner)& outliner = algo->ShapeBounds(i).Shape();
        if (e2 < e1 || outliner.IsNull() || outliner->OutLinedShape().IsNull()) continue;
        // A shape's lines are numbered in this map's order (see collect_lines).
        TopTools_IndexedMapOfShape edges;
        TopExp::MapShapes(outliner->OutLinedShape(), TopAbs_EDGE, edges);
        const std::size_t begin = lines.size();
        for (int k = 1; k <= edges.Extent() && e1 + k - 1 <= e2; ++k)
            lines.push_back({e1 + k - 1, TopoDS::Edge(edges(k)), {}});
        for (TopExp_Explorer face(outliner->OutLinedShape(), TopAbs_FACE); face.More(); face.Next()) {
            const TopoDS_Face& f = TopoDS::Face(face.Current());
            // A face the silhouettes were drawn on is a new one, made from the body's.
            const TopoDS_Shape old = outliner->DataStructure().NewSOldS(f);
            const int* piece = mesh.face_piece[static_cast<std::size_t>(i - 1)].Seek(
                old.IsNull() ? TopoDS_Shape(f) : old);
            if (!piece) continue;
            for (TopExp_Explorer edge(f.Oriented(TopAbs_FORWARD), TopAbs_EDGE); edge.More(); edge.Next()) {
                const TopoDS_Edge& e = TopoDS::Edge(edge.Current());
                const std::size_t line = begin + static_cast<std::size_t>(edges.FindIndex(e)) - 1;
                if (line < lines.size())
                    lines[line].uses.push_back({e, f, *piece});
            }
        }
    }
    chudware::pool::shared().parallel_for(static_cast<int>(lines.size()), [&](int n) {
        const Line& line = lines[static_cast<std::size_t>(n)];
        HLRBRep_EdgeData& edge = data->EDataArray().ChangeValue(line.index);
        if (edge.Vertical() || BRep_Tool::Degenerated(line.edge)) return;
        try {
            hide_line(LineSight(line.edge, line.uses, mesh.pieces, occluders, exact),
                      edge.Status(), occluders);
        } catch (const Standard_Failure&) {
            // Its geometry could not be evaluated; the line stays drawn as visible.
        }
    });
}

}  // namespace chudware::doc
