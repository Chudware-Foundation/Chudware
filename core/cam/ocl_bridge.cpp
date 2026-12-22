// core/cam/ocl_bridge.cpp — Chudware tools and meshes mapped onto OpenCAMLib cutters and
// surfaces. The only translation unit that includes OpenCAMLib headers.
#include "cam/ocl_bridge.h"

#include "cam/geometry.h"

#include <algorithm>
#include <cmath>
#include <thread>

#ifdef CHUDWARE_WITH_OCL
#include "ballcutter.hpp"
#include "batchdropcutter.hpp"
#include "bullcutter.hpp"
#include "ccpoint.hpp"
#include "clpoint.hpp"
#include "compositecutter.hpp"
#include "conecutter.hpp"
#include "cylcutter.hpp"
#include "numeric.hpp"
#include "point.hpp"
#include "stlsurf.hpp"
#include "triangle.hpp"
#include "waterline.hpp"
#endif

namespace chudware {
namespace cam {

#ifdef CHUDWARE_WITH_OCL

namespace {

constexpr double kPi = 3.14159265358979323846;

// OpenCAMLib's ConeCutter::facetDrop (pinned commit 1a450b7, upstream issue #187) stops at
// the tip contact and places the rim `length` instead of `center_height` above the tip, so
// on a facet steeper than the cone it reports the tip touching and the cutter drops into
// the material. Against a plane the cone touches at the tip or at the uphill point of its
// rim, whichever needs the higher tip: take that one, and leave everything else (edges,
// vertices, push-cutter) to upstream.
class ExactConeCutter : public ocl::ConeCutter {
public:
    ExactConeCutter(double d, double half_angle) : ocl::ConeCutter(d, half_angle) {}
    bool facetDrop(ocl::CLPoint& cl, const ocl::Triangle& t) const override {
        ocl::Point n = t.upNormal();
        if (ocl::isZero_tol(n.z)) return false;  // vertical facet: edges and vertices only
        const double a = n.x, b = n.y, c = n.z, d = -n.dot(t.p[0]);
        auto plane_z = [&](double x, double y) { return (-d - a * x - b * y) / c; };
        if (ocl::isZero_tol(n.x) && ocl::isZero_tol(n.y)) {
            ocl::CCPoint cc(cl.x, cl.y, t.p[0].z, ocl::FACET_TIP);
            return cl.liftZ_if_inFacet(cc.z, cc, t);
        }
        ocl::Point dir = n;
        dir.xyNormalize();  // downhill in XY; the rim touches uphill of the axis
        ocl::CCPoint tip(cl.x, cl.y, plane_z(cl.x, cl.y), ocl::FACET_TIP);
        ocl::CCPoint rim(cl.x - radius * dir.x, cl.y - radius * dir.y, 0.0, ocl::FACET_CYL);
        rim.z = plane_z(rim.x, rim.y);
        const double rim_tip_z = rim.z - center_height;
        if (rim_tip_z > tip.z) return cl.liftZ_if_inFacet(rim_tip_z, rim, t);
        return cl.liftZ_if_inFacet(tip.z, tip, t);
    }
};

// Whether (x, y, z) lies inside the closed mesh: crossings of a ray going up from it.
bool inside_solid(const TriMesh& m, double x, double y, double z) {
    // Off-grid nudge so the ray does not run exactly through a shared edge or vertex.
    x += 1.234567e-7;
    y += 2.345678e-7;
    int crossings = 0;
    for (const auto& t : m.tris) {
        const Vec3& a = m.verts[t[0]];
        const Vec3& b = m.verts[t[1]];
        const Vec3& c = m.verts[t[2]];
        const double d = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
        if (std::fabs(d) < 1e-15) continue;  // vertical or degenerate: the ray grazes it
        const double u = ((x - a.x) * (c.y - a.y) - (c.x - a.x) * (y - a.y)) / d;
        const double v = ((b.x - a.x) * (y - a.y) - (x - a.x) * (b.y - a.y)) / d;
        if (u < 0 || v < 0 || u + v > 1) continue;
        if (a.z + u * (b.z - a.z) + v * (c.z - a.z) > z) ++crossings;
    }
    return crossings % 2 == 1;
}

double clamp_threads() {
    // Leave one core for the GUI and the daemon's other work.
    unsigned n = std::thread::hardware_concurrency();
    return n > 1 ? n - 1 : 1;
}

}  // namespace

struct OclSurface::Impl {
    TriMesh mesh;
    ocl::STLSurf surf;
    // Every cutter part is owned here (a CompositeCutter keeps raw pointers to its parts).
    std::vector<std::unique_ptr<ocl::MillingCutter>> parts;
    const ocl::MillingCutter* cutter = nullptr;
    double lift = 0.0;  // the grown cutter's tip sits this far below the real tool's tip
    std::unique_ptr<ocl::BatchDropCutter> batch;
    std::unique_ptr<ocl::Waterline> water;  // built on first use: its two k-d trees cost

    template <class C, class... A>
    C* own(A&&... args) {
        auto p = std::make_unique<C>(std::forward<A>(args)...);
        C* raw = p.get();
        parts.push_back(std::move(p));
        return raw;
    }
    // A ball of diameter d1 blended tangentially into a cone of half-angle `half` that
    // widens to diameter d2 (OpenCAMLib's BallConeCutter layout, built from owned parts).
    const ocl::MillingCutter* ball_cone(double d1, double d2, double half) {
        auto* comp = own<ocl::CompositeCutter>();
        auto* ball = own<ocl::BallCutter>(d1, 1.0);
        auto* cone = own<ExactConeCutter>(d2, half);
        const double r1 = d1 * 0.5, r2 = d2 * 0.5;
        const double rcontact = r1 * std::cos(half);
        const double h1 = r1 - std::sqrt(r1 * r1 - rcontact * rcontact);
        const double cone_off = -(rcontact / std::tan(half) - h1);
        const double h2 = r2 / std::tan(half) + cone_off;
        comp->addCutter(*ball, rcontact, h1, 0.0);
        comp->addCutter(*cone, r2, h2, cone_off);
        return comp;
    }
};

bool OclSurface::available() { return true; }

std::unique_ptr<OclSurface> OclSurface::make(const TriMesh& mesh, const Tool& tool,
                                             double stock_to_leave) {
    if (mesh.tris.empty() || tool.diameter <= 0) return nullptr;
    auto impl = std::make_unique<Impl>();
    const double s = std::max(0.0, stock_to_leave);
    const double d = tool.diameter, r = d * 0.5;
    const double cr = std::clamp(tool.corner_radius, 0.0, r);
    const double len = std::max(tool.flute_length, d);
    switch (tool.type) {
        case ToolType::EndmillFlat: case ToolType::SlotMill: case ToolType::FaceMill:
            impl->cutter = s > 0 ? (ocl::MillingCutter*)impl->own<ocl::BullCutter>(d + 2 * s, s, len)
                                 : impl->own<ocl::CylCutter>(d, len);
            break;
        case ToolType::EndmillBall:
            if (tool.taper_angle > 0 && tool.taper_angle < 45 && tool.shank_diameter > d)
                impl->cutter = impl->ball_cone(d + 2 * s, tool.shank_diameter + 2 * s,
                                               tool.taper_angle * kPi / 180.0);
            else
                impl->cutter = impl->own<ocl::BallCutter>(d + 2 * s, len);
            break;
        case ToolType::EndmillBull:
            if (cr >= r - 1e-9)
                impl->cutter = impl->own<ocl::BallCutter>(d + 2 * s, len);
            else if (cr + s <= 1e-9)
                impl->cutter = impl->own<ocl::CylCutter>(d, len);
            else
                impl->cutter = impl->own<ocl::BullCutter>(d + 2 * s, cr + s, len);
            break;
        case ToolType::VBit: case ToolType::ChamferMill: case ToolType::SpotDrill:
        case ToolType::CenterDrill: {
            if (tool.tip_angle <= 0 || tool.tip_angle >= 180) return nullptr;
            const double half = tool.tip_angle * 0.5 * kPi / 180.0;
            impl->cutter = s > 0 ? impl->ball_cone(2 * s, d + 2 * s, half)
                                 : impl->own<ExactConeCutter>(d, half);
            break;
        }
        default:
            return nullptr;  // lathe inserts, drills, taps, cutting heads, probes
    }
    impl->lift = s;
    impl->mesh = mesh;
    for (const auto& t : mesh.tris) {
        const Vec3& p = mesh.verts[t[0]];
        const Vec3& q = mesh.verts[t[1]];
        const Vec3& w = mesh.verts[t[2]];
        const double ux = q.x - p.x, uy = q.y - p.y, uz = q.z - p.z;
        const double vx = w.x - p.x, vy = w.y - p.y, vz = w.z - p.z;
        const double cx = uy * vz - uz * vy, cy = uz * vx - ux * vz, cz = ux * vy - uy * vx;
        if (cx * cx + cy * cy + cz * cz < 1e-20) continue;  // degenerate: no normal
        impl->surf.addTriangle(ocl::Triangle(ocl::Point(p.x, p.y, p.z), ocl::Point(q.x, q.y, q.z),
                                             ocl::Point(w.x, w.y, w.z)));
    }
    if (impl->surf.size() == 0) return nullptr;
    const unsigned threads = (unsigned)clamp_threads();
    impl->batch = std::make_unique<ocl::BatchDropCutter>();
    impl->batch->setCutter(impl->cutter);
    impl->batch->setSTL(impl->surf);
    impl->batch->setThreads(threads);
    return std::unique_ptr<OclSurface>(new OclSurface(std::move(impl)));
}

OclSurface::OclSurface(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OclSurface::~OclSurface() = default;

std::vector<double> OclSurface::drop(const std::vector<Vec2>& xy, double floor_z) const {
    std::vector<double> out(xy.size(), floor_z);
    if (xy.empty()) return out;
    const double start = floor_z - impl_->lift;
    for (const Vec2& p : xy) {
        ocl::CLPoint cl(p.x, p.y, start);
        impl_->batch->appendPoint(cl);
    }
    impl_->batch->run();
    const std::vector<ocl::CLPoint> cls = impl_->batch->getCLPoints();
    impl_->batch->clearCLPoints();
    for (size_t i = 0; i < cls.size() && i < out.size(); ++i)
        out[i] = std::max(floor_z, cls[i].z + impl_->lift);
    return out;
}

std::vector<Vec3> OclSurface::drop_path(const Path2& path, double floor_z, double sampling,
                                        double tolerance, bool closed) const {
    std::vector<Vec3> out;
    if (path.empty()) return out;
    sampling = std::max(sampling, 1e-3);
    tolerance = std::max(tolerance, 1e-4);
    // Uniform samples first: every vertex, and no step longer than `sampling`.
    Path2 xy{path[0]};
    const size_t n = path.size(), segs = closed && n > 2 ? n : n - 1;
    for (size_t i = 0; i < segs; ++i) {
        const Vec2& a = path[i];
        const Vec2& b = path[(i + 1) % n];
        const double len = std::hypot(b.x - a.x, b.y - a.y);
        if (len < 1e-9) continue;
        const int steps = std::max(1, (int)std::ceil(len / sampling));
        for (int k = 1; k <= steps; ++k) {
            const double t = (double)k / steps;
            xy.push_back({a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)});
        }
    }
    std::vector<double> z = drop(xy, floor_z);
    out.reserve(xy.size());
    for (size_t i = 0; i < xy.size(); ++i) out.push_back({xy[i].x, xy[i].y, z[i]});
    // Then refine: the machine moves straight between points, so halve every step whose
    // midpoint on the cutter-location surface is more than `tolerance` off that line.
    // One parallel drop per pass; a step shorter than the tolerance is never split.
    std::vector<char> settled(out.size(), 0);
    for (int pass = 0; pass < 16; ++pass) {
        std::vector<size_t> at;
        Path2 mids;
        for (size_t i = 0; i + 1 < out.size(); ++i) {
            if (settled[i]) continue;
            const Vec3& a = out[i];
            const Vec3& b = out[i + 1];
            if (std::hypot(b.x - a.x, b.y - a.y) < 2 * tolerance) { settled[i] = 1; continue; }
            at.push_back(i);
            mids.push_back({(a.x + b.x) * 0.5, (a.y + b.y) * 0.5});
        }
        if (mids.empty()) break;
        const std::vector<double> mz = drop(mids, floor_z);
        std::vector<Vec3> next;
        std::vector<char> next_settled;
        next.reserve(out.size() + mids.size());
        size_t k = 0;
        for (size_t i = 0; i < out.size(); ++i) {
            next.push_back(out[i]);
            next_settled.push_back(settled[i]);
            if (k < at.size() && at[k] == i) {
                const double chord = (out[i].z + out[i + 1].z) * 0.5;
                if (std::fabs(mz[k] - chord) > tolerance) {
                    next.push_back({mids[k].x, mids[k].y, mz[k]});
                    next_settled.push_back(0);
                } else {
                    next_settled.back() = 1;
                }
                ++k;
            }
        }
        out.swap(next);
        settled.swap(next_settled);
    }
    return out;
}

std::vector<Path2> OclSurface::waterline(double z, double sampling) const {
    std::vector<Path2> out;
    if (!impl_->water) {
        impl_->water = std::make_unique<ocl::Waterline>();
        impl_->water->setCutter(impl_->cutter);
        impl_->water->setSTL(impl_->surf);
        impl_->water->setThreads((unsigned)clamp_threads());
    }
    impl_->water->reset();
    impl_->water->setSampling(std::max(sampling, 1e-3));
    impl_->water->setZ(z - impl_->lift);
    impl_->water->run();
    const auto before = [](const Vec2& a, const Vec2& b) {
        return a.x != b.x ? a.x < b.x : a.y < b.y;
    };
    for (const auto& loop : impl_->water->getLoops()) {
        Path2 p;
        p.reserve(loop.size());
        for (const auto& q : loop) {
            if (!p.empty() && std::hypot(p.back().x - q.x, p.back().y - q.y) < 1e-9) continue;
            p.push_back({q.x, q.y});
        }
        while (p.size() > 1 && std::hypot(p.front().x - p.back().x, p.front().y - p.back().y) < 1e-9)
            p.pop_back();
        if (p.size() < 3) continue;
        // OpenCAMLib keeps its points ordered by memory address, so where a loop starts and
        // which loop comes first change from run to run. The same part must cut the same way.
        size_t first = 0;
        for (size_t i = 1; i < p.size(); ++i)
            if (before(p[i], p[first])) first = i;
        std::rotate(p.begin(), p.begin() + first, p.end());
        out.push_back(std::move(p));
    }
    std::sort(out.begin(), out.end(), [&](const Path2& a, const Path2& b) {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(), before);
    });
    impl_->water->reset();
    // OpenCAMLib works on surfaces, not solids: inside a closed part the tool also
    // "fits", and those loops come back too. A loop is real when the space on its free
    // side (outside a loop nested an even number of times, inside an odd one) is not
    // inside the part. Single edges can give the wrong answer where the loop runs along a
    // face at this very height, so most of the edges looked at decide.
    std::vector<Path2> real;
    for (size_t i = 0; i < out.size(); ++i) {
        const Path2& p = out[i];
        int depth = 0;
        for (size_t j = 0; j < out.size(); ++j)
            if (j != i && geo::loop_in_polygon(p, out[j])) ++depth;
        // Left normal of an edge points into a CCW loop.
        const double side = (geo::is_ccw(p) ? 1.0 : -1.0) * (depth % 2 == 1 ? 1.0 : -1.0);
        constexpr size_t kMajority = 4;  // of 7
        size_t inside = 0, free = 0;
        for (size_t k = 0; inside < kMajority && free < kMajority; ++k) {
            const size_t at = k * p.size() / (2 * kMajority - 1);
            const Vec2& a = p[at];
            const Vec2& b = p[(at + 1) % p.size()];
            const double len = std::hypot(b.x - a.x, b.y - a.y);
            const double eps = std::min(1e-3, len * 0.25);
            const double fx = (a.x + b.x) * 0.5 - side * eps * (b.y - a.y) / len;
            const double fy = (a.y + b.y) * 0.5 + side * eps * (b.x - a.x) / len;
            ++(inside_solid(impl_->mesh, fx, fy, z) ? inside : free);
        }
        if (free == kMajority) real.push_back(p);
    }
    return real;
}

#else  // !CHUDWARE_WITH_OCL

struct OclSurface::Impl {};
bool OclSurface::available() { return false; }
std::unique_ptr<OclSurface> OclSurface::make(const TriMesh&, const Tool&, double) { return nullptr; }
OclSurface::OclSurface(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OclSurface::~OclSurface() = default;
std::vector<double> OclSurface::drop(const std::vector<Vec2>& xy, double floor_z) const {
    return std::vector<double>(xy.size(), floor_z);
}
std::vector<Vec3> OclSurface::drop_path(const Path2&, double, double, double, bool) const { return {}; }
std::vector<Path2> OclSurface::waterline(double, double) const { return {}; }

#endif

}  // namespace cam
}  // namespace chudware
