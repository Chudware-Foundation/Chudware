#include "doc/drawing_hide.h"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Copy.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepTopAdaptor_FClass2d.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <GCPnts_TangentialDeflection.hxx>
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
#include <gp_XY.hxx>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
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
        : mesh_(mesh), origin_(view.Location()), x_(view.XDirection()),
          y_(view.YDirection()), z_(view.Direction()) {
        double low[2] = {1e300, 1e300}, high[2] = {-1e300, -1e300};
        for (const HidingMesh::Triangle& t : mesh.triangles) {
            Flat flat;
            flat.triangle = static_cast<int>(&t - mesh.triangles.data());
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

    // Where a point falls in the view plane.
    gp_XY in_view(const gp_XYZ& p) const { return {p.Dot(x_.XYZ()), p.Dot(y_.XYZ())}; }

    bool hides(const gp_Pnt& point, int piece) const { return hiding(point, piece) >= 0; }

    // The face that lies between the viewer and `point`, which is just outside the surface of
    // `piece`, clear of the facets that stand off it. -1 when nothing does.
    int hiding(const gp_Pnt& point, int piece) const {
        if (flat_.empty()) return -1;
        const std::array<double, 3> q = to_view(point);
        for (int a = 0; a < 2; ++a)
            if (q[a] < low_[a] || q[a] > low_[a] + size_) return -1;
        // The meshes of two solids in contact can overlap by their deflection.
        const double from_own = q[2] + 1e-3;
        for (const int i : grid_[static_cast<std::size_t>(cell(1, q[1])) * cells_ + cell(0, q[0])]) {
            const Flat& t = flat_[static_cast<std::size_t>(i)];
            if (t.top <= from_own) return -1;
            const bool own = t.piece == piece;
            double top;
            if (t.over(q, top) && top > (own ? from_own : q[2] + t.overlap)) return t.face;
        }
        return -1;
    }

    // Whether `face` is above `point` by its facets, away from its outlines: 1 or 0, and -1
    // where the two are too close to tell.
    int above(const gp_Pnt& point, int face) const {
        const std::array<double, 3> q = to_view(point);
        for (int a = 0; a < 2; ++a)
            if (q[a] < low_[a] || q[a] > low_[a] + size_) return 0;
        const double close = 2.0 * coarsest_;
        for (const int i : grid_[static_cast<std::size_t>(cell(1, q[1])) * cells_ + cell(0, q[0])]) {
            const Flat& t = flat_[static_cast<std::size_t>(i)];
            if (t.top <= q[2] - close) break;
            double top;
            if (t.face != face || !t.over(q, top) || top <= q[2] - close) continue;
            return top > q[2] + close ? 1 : -1;
        }
        return 0;
    }

    // Whether the freeform `face` itself is more than `from` above `point`. The search for that
    // starts from its triangles near the point; one that knows only the surface takes a hundred
    // times as long on a coil spring.
    bool surface_above(const gp_Pnt& point, int face, double from, const BRepAdaptor_Surface& surface,
                       const BRepTopAdaptor_FClass2d& domain) const {
        const std::array<double, 3> q = to_view(point);
        const double reach = 4.0 * coarsest_;
        std::set<int> tried;
        for (int y = cell(1, q[1] - reach); y <= cell(1, q[1] + reach); ++y)
            for (int x = cell(0, q[0] - reach); x <= cell(0, q[0] + reach); ++x)
                for (const int i : grid_[static_cast<std::size_t>(y) * cells_ + x]) {
                    const Flat& t = flat_[static_cast<std::size_t>(i)];
                    if (t.top <= q[2] - reach) break;
                    if (t.face != face) continue;
                    bool beside = false;
                    for (int a = 0; a < 2 && !beside; ++a)
                        beside = std::min({t.p[0][a], t.p[1][a], t.p[2][a]}) > q[a] + reach ||
                                 std::max({t.p[0][a], t.p[1][a], t.p[2][a]}) < q[a] - reach;
                    if (beside || !tried.insert(i).second) continue;
                    const auto& uv = mesh_.triangles[static_cast<std::size_t>(t.triangle)].uv;
                    gp_XY at = (uv[0] + uv[1] + uv[2]) / 3.0;
                    // It stays among the neighbours of the triangle: they start searches too.
                    const double stray = 4.0 * std::max((uv[1] - uv[0]).Modulus(), (uv[2] - uv[0]).Modulus());
                    const gp_XY start = at;
                    for (int turn = 0; turn < 12 && (at - start).Modulus() <= stray; ++turn) {
                        gp_Pnt p;
                        gp_Vec du, dv;
                        surface.D1(at.X(), at.Y(), p, du, dv);
                        const std::array<double, 3> v = to_view(p);
                        const gp_XY gap(q[0] - v[0], q[1] - v[1]);
                        if (gap.Modulus() < 1e-7) {
                            if (v[2] > q[2] + from && domain.Perform(gp_Pnt2d(at)) != TopAbs_OUT) return true;
                            break;
                        }
                        const gp_XY a = in_view(du.XYZ()), b = in_view(dv.XYZ());
                        const double det = a.Crossed(b);
                        if (std::abs(det) < 1e-9 * a.Modulus() * b.Modulus() || det == 0.0) break;
                        at += gp_XY(gap.Crossed(b) / det, a.Crossed(gap) / det);
                    }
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
        int piece, face, triangle;

        // Whether it covers the point `q` of the view; `height` is that of the triangle there.
        bool over(const std::array<double, 3>& q, double& height) const {
            height = 0.0;
            for (int k = 0; k < 3; ++k) {
                const auto& a = p[(k + 1) % 3];
                const auto& b = p[(k + 2) % 3];
                const double weight =
                    ((a[0] - q[0]) * (b[1] - q[1]) - (b[0] - q[0]) * (a[1] - q[1])) / area;
                if (weight < -1e-9) return false;
                height += weight * p[k][2];
            }
            return true;
        }
    };
    std::array<double, 3> to_view(const gp_Pnt& p) const {
        const gp_Vec v(origin_, p);
        return {v.Dot(gp_Vec(x_)), v.Dot(gp_Vec(y_)), v.Dot(gp_Vec(z_))};
    }
    int cell(int axis, double value) const {
        return std::clamp(static_cast<int>((value - low_[axis]) / size_ * cells_), 0, cells_ - 1);
    }

    const HidingMesh& mesh_;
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

    // The first of `candidates` that lies between the viewer and `point`, or -1.
    int hiding(const gp_Pnt& point, const gp_Dir& toward_viewer, const std::vector<int>& candidates,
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
            if (hit) return i;
        }
        return -1;
    }

    // The same all the way to the viewer, with a quicker search on freeform faces.
    int hiding(const gp_Pnt& point, const Occluders& occluders, const std::vector<int>& candidates,
               double from) const {
        std::vector<int> others;
        for (const int i : candidates) {
            Rays& rays = rays_[static_cast<std::size_t>(i)];
            std::unique_ptr<Freeform> form;
            {
                const std::lock_guard<std::mutex> lock(rays.mutex);
                if (!rays.forms.empty()) {
                    form = std::move(rays.forms.back());
                    rays.forms.pop_back();
                }
            }
            if (!form) form = std::make_unique<Freeform>(faces_[static_cast<std::size_t>(i)]);
            const GeomAbs_SurfaceType type = form->surface.GetType();
            const bool freeform = type == GeomAbs_BezierSurface || type == GeomAbs_BSplineSurface;
            const bool above =
                freeform && occluders.surface_above(point, i, from, form->surface, form->domain);
            {
                const std::lock_guard<std::mutex> lock(rays.mutex);
                rays.forms.push_back(std::move(form));
            }
            if (above) return i;
            if (!freeform) others.push_back(i);
        }
        return hiding(point, occluders.toward_viewer(), others, from, 1e100);
    }

private:
    struct Freeform {
        explicit Freeform(const TopoDS_Face& face) : surface(face, Standard_False), domain(face, 1e-7) {}
        BRepAdaptor_Surface surface;
        BRepTopAdaptor_FClass2d domain;
    };
    struct Rays {  // both keep what they last worked out, so each thread takes its own
        std::mutex mutex;
        std::vector<std::unique_ptr<IntCurvesFace_Intersector>> idle;
        std::vector<std::unique_ptr<Freeform>> forms;
    };
    const std::vector<TopoDS_Face>& faces_;
    mutable std::vector<Rays> rays_;
};

// A line of the view on one of the faces it belongs to.
struct LineOnFace {
    TopoDS_Edge edge;  // as the face, taken forward, uses it
    TopoDS_Face face;
    int piece;
    int index;  // of the face, in the mesh
};

// The lines of the view that bound its faces: their edges and silhouettes.
class Outlines {
public:
    Outlines(const Occluders& view, std::size_t faces) : view_(view), of_face_(faces) {}

    void add(int face, const TopoDS_Edge& edge) { of_face_[static_cast<std::size_t>(face)].push_back({edge, {}}); }

    // Call once per face, before asking for crossings.
    void trace(std::size_t face) {
        for (Outline& line : of_face_[face]) {
            if (BRep_Tool::Degenerated(line.edge)) continue;
            const BRepAdaptor_Curve curve(line.edge);
            GCPnts_TangentialDeflection points(curve, 0.35, 0.5 * view_.coarsest());
            for (int i = 1; i <= points.NbPoints(); ++i)
                line.points.push_back({points.Parameter(i), view_.in_view(points.Value(i).XYZ())});
        }
    }
    std::size_t faces() const { return of_face_.size(); }

    // Whether an outline of `face` may pass within `distance` of `point` in the view.
    bool pass(int face, const gp_Pnt& point, double distance) const {
        const std::vector<Outline>& lines = of_face_[static_cast<std::size_t>(face)];
        const gp_XY here = view_.in_view(point.XYZ());
        for (const Outline& line : lines) {
            if (line.points.empty()) return true;  // it could not be traced
            for (std::size_t i = 1; i < line.points.size(); ++i)
                if (off(here, line.points[i - 1].second, line.points[i].second).first < distance) return true;
        }
        return lines.empty();
    }

    // Sort the outlines by where they are in the view. Call once, after tracing them all.
    void arrange() {
        gp_XY high(-1e300, -1e300);
        low_ = -high;
        for (const std::vector<Outline>& lines : of_face_)
            for (const Outline& line : lines)
                for (const auto& [u, p] : line.points)
                    for (int a = 1; a <= 2; ++a) {
                        low_.SetCoord(a, std::min(low_.Coord(a), p.Coord(a)));
                        high.SetCoord(a, std::max(high.Coord(a), p.Coord(a)));
                    }
        std::size_t count = 0;
        for (const std::vector<Outline>& lines : of_face_)
            for (const Outline& line : lines) count += line.points.size();
        cells_ = std::clamp(static_cast<int>(std::sqrt(static_cast<double>(count))), 1, 1024);
        size_ = std::max({high.X() - low_.X(), high.Y() - low_.Y(), 1e-9});
        grid_.resize(static_cast<std::size_t>(cells_) * static_cast<std::size_t>(cells_));
        for (const std::vector<Outline>& lines : of_face_)
            for (const Outline& line : lines)
                for (std::size_t i = 1; i < line.points.size(); ++i)
                    each_cell(line.points[i - 1].second, line.points[i].second, 0.0,
                              [&](std::size_t cell) { grid_[cell].push_back({&line, i}); });
    }

    struct Crossing {
        double at;
        double per_mm;  // how far along the line, as a parameter, it gets 1 mm away from the outline
    };

    // Where `curve` crosses, in the view, the outlines that lie nearer to the viewer, in order.
    std::vector<Crossing> crossings(const BRepAdaptor_Curve& curve, const TopoDS_Edge& edge, double first,
                                  double last) const {
        const double close = view_.coarsest();
        std::vector<Crossing> all;
        GCPnts_TangentialDeflection points(curve, first, last, 0.35, 0.5 * close);
        std::vector<std::pair<const Outline*, std::size_t>> nearby;
        for (int n = 1; n < points.NbPoints(); ++n) {
            const double from = points.Parameter(n), to = points.Parameter(n + 1);
            const gp_XY a = view_.in_view(points.Value(n).XYZ()), b = view_.in_view(points.Value(n + 1).XYZ());
            nearby.clear();
            each_cell(a, b, close, [&](std::size_t cell) {
                nearby.insert(nearby.end(), grid_[cell].begin(), grid_[cell].end());
            });
            std::sort(nearby.begin(), nearby.end());
            nearby.erase(std::unique(nearby.begin(), nearby.end()), nearby.end());
            for (const auto& [line, i] : nearby) {
                if (line->edge.IsSame(edge)) continue;
                const auto& [other_from, c] = line->points[i - 1];
                const auto& [other_to, d] = line->points[i];
                const gp_XY along = b - a, across = d - c;
                const double det = along.Crossed(across);
                if (std::abs(det) < 1e-9 * along.Modulus() * across.Modulus() || det == 0.0) continue;
                // The traces stand off the curves by up to `close`, which moves a shallow crossing far.
                const double s = (c - a).Crossed(across) / det, t = (c - a).Crossed(along) / det;
                const double slack = close * along.Modulus() * across.Modulus() / std::abs(det);
                if (s < -slack / along.Modulus() || s > 1.0 + slack / along.Modulus() ||
                    t < -slack / across.Modulus() || t > 1.0 + slack / across.Modulus()) continue;
                const BRepAdaptor_Curve other(line->edge);
                const auto at = meet(curve, other, from + std::clamp(s, 0.0, 1.0) * (to - from),
                                     other_from + std::clamp(t, 0.0, 1.0) * (other_to - other_from));
                if (!at || !(at->first > first && at->first < last)) continue;
                gp_Pnt here, there;
                gp_Vec onward, outline;
                curve.D1(at->first, here, onward);
                other.D1(at->second, there, outline);
                if (gp_Vec(here, there).Dot(gp_Vec(view_.toward_viewer())) < 1e-6) continue;
                const gp_XY way = view_.in_view(outline.XYZ());
                all.push_back({at->first, way.Modulus() / std::abs(view_.in_view(onward.XYZ()).Crossed(way))});
            }
        }
        std::sort(all.begin(), all.end(), [](const Crossing& a, const Crossing& b) { return a.at < b.at; });
        return all;
    }

private:
    struct Outline {
        TopoDS_Edge edge;
        std::vector<std::pair<double, gp_XY>> points;  // parameters, and where they fall
    };

    // How far `point` is from the segment `a`-`b`, and how far along it, 0 to 1, the nearest point.
    static std::pair<double, double> off(const gp_XY& point, const gp_XY& a, const gp_XY& b) {
        const gp_XY along = b - a, from = point - a;
        const double t = std::clamp(from.Dot(along) / std::max(along.SquareModulus(), 1e-24), 0.0, 1.0);
        return {(from - along * t).Modulus(), t};
    }

    // Calls `use` with the cells that the line from `a` to `b` passes within `margin`.
    template <class Use>
    void each_cell(const gp_XY& a, const gp_XY& b, double margin, Use use) const {
        const auto cell = [&](double value, int axis) {
            return std::clamp(static_cast<int>((value - low_.Coord(axis)) / size_ * cells_), 0, cells_ - 1);
        };
        const gp_XY& under = a.Y() < b.Y() ? a : b;
        const gp_XY& over = a.Y() < b.Y() ? b : a;
        const double rise = over.Y() - under.Y(), height = size_ / cells_;
        const int bottom = cell(under.Y() - margin, 2), top = cell(over.Y() + margin, 2);
        for (int y = bottom; y <= top; ++y) {
            // The part of the line that lies in this row, or near it.
            const double row = low_.Y() + y * height;
            const auto x_at = [&](double level) {
                const double t = rise > 0.0 ? std::clamp((level - under.Y()) / rise, 0.0, 1.0) : 0.0;
                return under.X() + t * (over.X() - under.X());
            };
            const double one = bottom == top ? a.X() : x_at(row - margin - 1e-9 * size_);
            const double two = bottom == top ? b.X() : x_at(row + height + margin + 1e-9 * size_);
            for (int x = cell(std::min(one, two) - margin, 1); x <= cell(std::max(one, two) + margin, 1); ++x)
                use(static_cast<std::size_t>(y) * static_cast<std::size_t>(cells_) + static_cast<std::size_t>(x));
        }
    }

    // Newton's method on the two curves as the view shows them, from the parameters `u` and `v`;
    // gives those where they meet.
    std::optional<std::pair<double, double>> meet(const BRepAdaptor_Curve& one, const BRepAdaptor_Curve& other, double u,
                               double v) const {
        for (int turn = 0; turn < 12; ++turn) {
            gp_Pnt p, q;
            gp_Vec dp, dq;
            one.D1(u, p, dp);
            other.D1(v, q, dq);
            const gp_XY gap = view_.in_view(q.XYZ() - p.XYZ());
            const gp_XY a = view_.in_view(dp.XYZ()), b = view_.in_view(dq.XYZ());
            const double det = b.Crossed(a);
            if (std::abs(det) < 1e-3 * a.Modulus() * b.Modulus() || det == 0.0) return std::nullopt;
            if (gap.Modulus() < 1e-7) {
                const double slack = 1e-6 / b.Modulus();
                if (v < other.FirstParameter() - slack || v > other.LastParameter() + slack) return std::nullopt;
                return std::make_pair(u, v);
            }
            u += b.Crossed(gap) / det;
            v += a.Crossed(gap) / det;
        }
        return std::nullopt;
    }

    const Occluders& view_;
    std::vector<std::vector<Outline>> of_face_;
    std::vector<std::vector<std::pair<const Outline*, std::size_t>>> grid_;  // a trace and one of its steps
    gp_XY low_;
    double size_ = 1.0;
    int cells_ = 1;
};

// Tells whether points of one line can be seen.
class LineSight {
public:
    LineSight(const TopoDS_Edge& edge, const std::vector<LineOnFace>& uses,
              const std::vector<HidingMesh::Piece>& pieces, const Occluders& occluders,
              const ExactFaces& exact, const Outlines& outlines)
        : curve_(edge), occluders_(occluders), exact_(exact), outlines_(outlines) {
        for (const LineOnFace& use : uses) {
            Side side{BRepAdaptor_Surface(use.face, Standard_False), nullptr, use.edge.Orientation() == TopAbs_INTERNAL,
                      use.face.Orientation() == TopAbs_REVERSED,
                      use.edge.Orientation() == TopAbs_REVERSED, use.piece,
                      pieces[static_cast<std::size_t>(use.piece)].solid,
                      2.0 * pieces[static_cast<std::size_t>(use.piece)].deflection};
            double first, last;
            side.pcurve = BRep_Tool::CurveOnSurface(use.edge, use.face, first, last);
            if (side.pcurve.IsNull()) continue;
            if (side.inside || side.surface.GetType() >= GeomAbs_BezierSurface) loose_.push_back(use.index);
            sides_.push_back(std::move(side));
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

    // Whether it is visible by the exact faces alone, which is slow: by all of them, or from `only`
    // these. `found` gets those that hide the line.
    bool visible_exactly(double u, const std::vector<int>* only, std::vector<int>* found) const {
        return seen_from(u, Look::Exact, only, found);
    }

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

    // Whether something hides the point beside `line` that is as far off it as `look` asks, of the
    // distance `off`.
    bool hides(const gp_Pnt& line, const gp_Vec& off, const Side& side, Look look,
               const std::vector<int>* only, std::vector<int>* found) const {
        const gp_Pnt point = line.Translated(off * distance(look));
        int face = -1;
        if (look == Look::Facets) {
            face = occluders_.hiding(point, side.piece);
        } else if (look == Look::ExactNearby) {
            face = exact_.hiding(point, occluders_.toward_viewer(),
                                 occluders_.faces_above(point, side.clear, false),
                                 distance(look) * side.clear, 2.0 * kNearby * side.clear);
        } else {
            // The facets of a face tell it as well as the face itself, except near its outlines.
            std::vector<int> unsure;
            for (const int f : only ? *only : occluders_.faces_above(point, occluders_.coarsest(), true)) {
                const int above =
                    outlines_.pass(f, point, 4.0 * occluders_.coarsest()) ? -1 : occluders_.above(point, f);
                if (above > 0) face = f;
                if (above > 0) break;
                if (above < 0) unsure.push_back(f);
            }
            // A silhouette, or an edge of a freeform face, runs a little off its surface, which can
            // then cover a point as near as this one. What that surface has right in front of the
            // point hides it only if it does from farther off too.
            const auto own = std::stable_partition(unsure.begin(), unsure.end(), [&](int f) {
                return std::find(loose_.begin(), loose_.end(), f) == loose_.end();
            });
            const std::vector<int> loose(own, unsure.end());
            unsure.erase(own, unsure.end());
            if (face < 0) face = exact_.hiding(point, occluders_, unsure, distance(look) * side.clear);
            if (face < 0) face = exact_.hiding(point, occluders_, loose, 4.0 * side.clear);
            if (face < 0) {
                face = exact_.hiding(point, occluders_, loose, distance(look) * side.clear);
                if (face >= 0)
                    face = exact_.hiding(line.Translated(off * 0.2), occluders_, loose, 0.2 * side.clear);
            }
        }
        if (found && face >= 0) found->push_back(face);
        return face >= 0;
    }

    // An edge is seen where a face beside it that is turned to the viewer is seen; a
    // silhouette where the space just outside its surface is. The foot of a wall seen
    // edge-on falls on the top of that wall, which is drawn instead.
    bool seen_from(double u, Look look, const std::vector<int>* only = nullptr,
                   std::vector<int>* found = nullptr) const {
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
                seen = seen || !hides(point, (side.reversed ? -normal : normal) * side.clear, side, look,
                                      only, found);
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
                seen = !hides(point, middle.Normalized() * (side.clear / std::max(half, 0.1)), side, look,
                              only, found);
        }
        for (const Beside& at : besides) {
            const double facing = at.normal.Dot(toward);
            if (at.side->solid ? facing < 1e-6 : std::abs(facing) < 1e-6) continue;
            seen = seen || !hides(at.point, at.normal * at.side->clear, *at.side, look, only, found);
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
    std::vector<int> loose_;  // the faces of this line that it may run a little off
    const Occluders& occluders_;
    const ExactFaces& exact_;
    const Outlines& outlines_;
};

void hide_line(const LineSight& sight, HLRAlgo_EdgeStatus& status, const Occluders& occluders,
               const Outlines& outlines, const TopoDS_Edge& edge) {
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
    const double per_mm = (last - first) / std::max(length, 1e-9);
    // What hides a line changes only where the line passes an outline in front of it or runs into
    // a face. So it is looked at between every two crossings, however short, and at even steps.
    std::vector<Outlines::Crossing> cuts = outlines.crossings(sight.curve(), edge, first, last);
    constexpr double kApart = 0.002;  // mm; crossings nearer than this are one
    cuts.erase(std::unique(cuts.begin(), cuts.end(),
                           [&](const auto& a, const auto& b) { return b.at - a.at < kApart * per_mm; }),
               cuts.end());
    struct Look {
        double at;
        bool exactly;  // too close to outlines for the facets to tell
    };
    std::vector<Look> looks;
    for (int i = 0; i < samples; ++i) looks.push_back({first + (i + 0.5) * step, false});
    for (std::size_t i = 0; i <= cuts.size() && !cuts.empty(); ++i) {
        const double from = i ? cuts[i - 1].at : first, to = i < cuts.size() ? cuts[i].at : last;
        if (to - from > kApart * per_mm) looks.push_back({0.5 * (from + to), to - from < 2.0 * step});
    }
    std::sort(looks.begin(), looks.end(), [](const Look& a, const Look& b) { return a.at < b.at; });
    // A line can stay as near to an outline as the facets are off for long, on either side.
    for (const Outlines::Crossing& cut : cuts) {
        const double unsure = 2.0 * occluders.coarsest() * cut.per_mm;
        for (auto near_it = std::lower_bound(looks.begin(), looks.end(), cut.at - unsure,
                                             [](const Look& a, double u) { return a.at < u; });
             near_it != looks.end() && near_it->at < cut.at + unsure; ++near_it)
            near_it->exactly = true;
    }
    const auto look = [&](const Look& at) {
        return at.exactly ? sight.visible_exactly(at.at, nullptr, nullptr) : sight.visible(at.at);
    };
    double start = first;  // of the stretch being followed
    double at = looks.front().at;
    bool seen = look(looks.front()), sure = true;  // whether `start` is exact
    struct Stretch {
        double from, to;
        bool seen, exact;  // whether both ends are
    };
    std::vector<Stretch> stretches;
    const auto finish = [&](double end, bool exact) {
        stretches.push_back({start, end, seen, sure && exact});
        start = end;
        sure = exact;
    };
    // Where the line runs into a face there is no outline: the exact faces say where, once two
    // points are found, one on each side, that they tell apart.
    const double reach = 3.0 * occluders.coarsest() * per_mm, nearest = 1e-5 * per_mm;
    const auto narrowed = [&](double crossing) -> std::optional<double> {
        const auto beyond = [&](bool visible) -> std::optional<double> {
            const double way = visible == seen ? -1.0 : 1.0;
            for (double far_off = reach;; far_off *= 2.0) {
                const double u = std::clamp(crossing + way * far_off, start, last);
                if (sight.visible_exactly(u, nullptr, nullptr) == visible) return u;
                if (u == start || u == last || far_off > 4.0 * step + reach) return std::nullopt;
            }
        };
        std::optional<double> clear = beyond(true), hidden = beyond(false);
        if (!clear || !hidden) return std::nullopt;
        while (std::abs(*hidden - *clear) > nearest) {
            const double middle = 0.5 * (*clear + *hidden);
            (sight.visible_exactly(middle, nullptr, nullptr) ? clear : hidden) = middle;
        }
        return clear;
    };
    for (std::size_t i = 1; i < looks.size(); ++i) {
        const double next = looks[i].at;
        if (look(looks[i]) != seen) {
            // The crossing it changes at has it seen on one side and hidden on the other.
            std::optional<double> end;
            for (std::size_t k = 0; k < cuts.size(); ++k) {
                const double u = cuts[k].at;
                if (u <= start || u < at - reach || u > next + reach) continue;
                // Far enough to either side to be clear of the outline, but not past the next one.
                const double before = std::min(kApart * cuts[k].per_mm, 0.5 * (u - (k ? cuts[k - 1].at : first)));
                const double after =
                    std::min(kApart * cuts[k].per_mm, 0.5 * ((k + 1 < cuts.size() ? cuts[k + 1].at : last) - u));
                if (sight.visible_exactly(u - before, nullptr, nullptr) != seen ||
                    sight.visible_exactly(u + after, nullptr, nullptr) == seen) continue;
                if (!end || std::abs(u - 0.5 * (at + next)) < std::abs(*end - 0.5 * (at + next))) end = u;
            }
            if (!end) {
                // A mesh can have a hole that its face has not: the exact faces have the last word.
                if (!looks[i].exactly && sight.visible_exactly(next, nullptr, nullptr) == seen) {
                    at = next;
                    continue;
                }
                double same = at, other = next;
                for (int halving = 0; halving < 10; ++halving) {
                    const double middle = 0.5 * (same + other);
                    (sight.visible(middle) == seen ? same : other) = middle;
                }
                end = narrowed(0.5 * (same + other));
                if (!end) {
                    finish(0.5 * (same + other), false);
                    seen = !seen;
                    at = next;
                    continue;
                }
            }
            finish(*end, true);
            seen = !seen;
        }
        at = next;
    }
    finish(last, true);
    for (Stretch& stretch : stretches) {
        // Beside an outline that it does not cross, a line can lie too near for the facets to tell.
        stretch.seen = sight.visible_exactly(0.5 * (stretch.from + stretch.to), nullptr, nullptr);
        // One that shows for less than a sample between ends that are not exact is the meshes
        // disagreeing.
        if (!stretch.seen || (stretch.to - stretch.from < step && !stretch.exact))
            status.Hide(stretch.from, first_tolerance, stretch.to, last_tolerance, Standard_False, Standard_False);
    }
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
        HidingMesh::Faces& face_index = mesh.face_index.emplace_back();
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
                const int face = static_cast<int>(mesh.faces.size());
                face_index.Bind(original.Current(), face);
                mesh.face_piece.push_back(piece);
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
                                               faceted->Node(c).Transformed(place)}, piece, face, {}});
                    if (faceted->HasUVNodes())
                        mesh.triangles.back().uv = {faceted->UVNode(a).XY(), faceted->UVNode(b).XY(),
                                                    faceted->UVNode(c).XY()};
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
    Outlines outlines(occluders, mesh.faces.size());
    struct Line {
        int index;
        TopoDS_Edge edge;
        std::vector<LineOnFace> uses;
    };
    std::vector<Line> lines;
    const int shapes = std::min(algo->NbShapes(), static_cast<int>(mesh.face_index.size()));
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
            const int* known = mesh.face_index[static_cast<std::size_t>(i - 1)].Seek(
                old.IsNull() ? TopoDS_Shape(f) : old);
            if (!known) continue;
            const int piece = mesh.face_piece[static_cast<std::size_t>(*known)];
            for (TopExp_Explorer edge(f.Oriented(TopAbs_FORWARD), TopAbs_EDGE); edge.More(); edge.Next()) {
                const TopoDS_Edge& e = TopoDS::Edge(edge.Current());
                const std::size_t line = begin + static_cast<std::size_t>(edges.FindIndex(e)) - 1;
                if (line < lines.size())
                    lines[line].uses.push_back({e, f, piece, *known});
                outlines.add(*known, e);
            }
        }
    }
    chudware::pool::shared().parallel_for(static_cast<int>(outlines.faces()), [&](int n) {
        try {
            outlines.trace(static_cast<std::size_t>(n));
        } catch (const Standard_Failure&) {
            // The exact faces place the crossings that its outlines would have.
        }
    });
    outlines.arrange();
    chudware::pool::shared().parallel_for(static_cast<int>(lines.size()), [&](int n) {
        const Line& line = lines[static_cast<std::size_t>(n)];
        HLRBRep_EdgeData& edge = data->EDataArray().ChangeValue(line.index);
        if (edge.Vertical() || BRep_Tool::Degenerated(line.edge)) return;
        try {
            hide_line(LineSight(line.edge, line.uses, mesh.pieces, occluders, exact, outlines),
                      edge.Status(), occluders, outlines, line.edge);
        } catch (const Standard_Failure&) {
            // Its geometry could not be evaluated; the line stays drawn as visible.
        }
    });
}

}  // namespace chudware::doc
