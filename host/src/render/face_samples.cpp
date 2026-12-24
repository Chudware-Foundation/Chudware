#include "face_samples.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <map>
#include <utility>

namespace render {
namespace {

struct V {
    double x = 0, y = 0, z = 0;
};
V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V operator*(V a, double s) { return {a.x * s, a.y * s, a.z * s}; }
double dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double length(V a) { return std::sqrt(dot(a, a)); }
V unit(V a) {
    const double l = length(a);
    return l > 0 ? a * (1.0 / l) : a;
}

struct Tri {
    V p[3];
    V n;          // unit facet normal, outward (AICM triangles are CCW from outside)
    double area;
};

std::vector<Tri> faceTriangles(const BodyMesh& b, const FaceRange& f) {
    std::vector<Tri> out;
    out.reserve(f.tri_count);
    for (uint32_t t = 0; t < f.tri_count; ++t) {
        const size_t base = (size_t(f.first_tri) + t) * 3;
        if (base + 2 >= b.idx.size()) break;
        Tri tri;
        for (int k = 0; k < 3; ++k) {
            const float* p = &b.pos[size_t(b.idx[base + k]) * 3];
            tri.p[k] = {p[0], p[1], p[2]};
        }
        const V c = cross(tri.p[1] - tri.p[0], tri.p[2] - tri.p[0]);
        tri.area = 0.5 * length(c);
        if (!(tri.area > 1e-12)) continue;
        tri.n = unit(c);
        out.push_back(tri);
    }
    return out;
}

// Distance along the ray (o, unit d) to the triangle, or -1.
double rayHit(const Tri& t, V o, V d) {
    const V e1 = t.p[1] - t.p[0], e2 = t.p[2] - t.p[0], q = cross(d, e2);
    const double det = dot(e1, q);
    if (std::fabs(det) < 1e-12 * t.area) return -1;
    const V s = o - t.p[0];
    const double u = dot(s, q) / det;
    if (u < -1e-9 || u > 1 + 1e-9) return -1;
    const V r = cross(s, e1);
    const double v = dot(d, r) / det;
    if (v < -1e-9 || u + v > 1 + 1e-9) return -1;
    return dot(e2, r) / det;
}

V anyPerpendicular(V a) {
    return unit(cross(a, std::fabs(a.x) < 0.9 ? V{1, 0, 0} : V{0, 1, 0}));
}

struct Hit {
    V p, n;
};

// The face point the ray meets first, if any.
bool castOnFace(const std::vector<Tri>& tris, V o, V d, Hit& hit) {
    double best = DBL_MAX;
    for (const Tri& t : tris) {
        const double s = rayHit(t, o, d);
        if (s > 0 && s < best) {
            best = s;
            hit = {o + d * s, t.n};
        }
    }
    return best < DBL_MAX;
}

void sampleFlat(const std::vector<Tri>& tris, V n, std::vector<Hit>& out) {
    V u = anyPerpendicular(n);
    // Follow the longest outline edge (one that no second triangle shares), so the grid lines
    // up with the face and not with a diagonal of its triangles.
    using Key = std::array<double, 3>;
    std::map<std::pair<Key, Key>, int> uses;
    const auto edgeKey = [](const V& a, const V& b) {
        const Key p{a.x, a.y, a.z}, q{b.x, b.y, b.z};
        return p < q ? std::make_pair(p, q) : std::make_pair(q, p);
    };
    for (const Tri& t : tris)
        for (int k = 0; k < 3; ++k) ++uses[edgeKey(t.p[k], t.p[(k + 1) % 3])];
    double longest = 0;
    for (const Tri& t : tris)
        for (int k = 0; k < 3; ++k) {
            const V e = t.p[(k + 1) % 3] - t.p[k];
            if (length(e) > longest * (1 + 1e-6) && uses[edgeKey(t.p[k], t.p[(k + 1) % 3])] == 1) {
                longest = length(e);
                u = unit(e - n * dot(e, n));
            }
        }
    const V w = cross(n, u);
    double lo[2] = {DBL_MAX, DBL_MAX}, hi[2] = {-DBL_MAX, -DBL_MAX};
    for (const Tri& t : tris)
        for (const V& p : t.p) {
            const double c[2] = {dot(p, u), dot(p, w)};
            for (int k = 0; k < 2; ++k) {
                lo[k] = std::min(lo[k], c[k]);
                hi[k] = std::max(hi[k], c[k]);
            }
        }
    const double lift = std::max(hi[0] - lo[0], hi[1] - lo[1]);
    const double h = dot(tris[0].p[0], n) + lift;
    // A grid can miss a narrow frame around a big hole; a finer one then finds it.
    for (int cells : {3, 5, 9}) {
        out.clear();
        for (int j = 0; j < cells; ++j)
            for (int i = 0; i < cells; ++i) {
                const V o = u * (lo[0] + (hi[0] - lo[0]) * (i + 0.5) / cells) +
                            w * (lo[1] + (hi[1] - lo[1]) * (j + 0.5) / cells) + n * h;
                Hit hit;
                if (castOnFace(tris, o, n * -1.0, hit)) out.push_back(hit);
            }
        if (out.size() >= 5) return;
    }
}

// Normals of a cylinder or cone lie on one plane n.axis = const, and every normal line meets
// the axis. False when the face is neither.
bool revolvedAxis(const std::vector<Tri>& tris, V& axis, V& centre) {
    const V n0 = tris[0].n;
    V n1 = n0;
    double far1 = 0;
    for (const Tri& t : tris)
        if (length(t.n - n0) > far1) {
            far1 = length(t.n - n0);
            n1 = t.n;
        }
    V c;
    for (const Tri& t : tris) {
        const V x = cross(n1 - n0, t.n - n0);
        if (length(x) > length(c)) c = x;
    }
    if (length(c) < 1e-3) {
        // Too few normals to span a plane (a shallow arc, a half bore meshed in two strips).
        c = cross(n0, n1);
        if (length(c) < 1e-3) return false;
    }
    axis = unit(c);
    for (const Tri& t : tris)
        if (std::fabs(dot(t.n - n0, axis)) > 0.02) return false;
    // Least squares for the point nearest every normal line, in the plane across the axis.
    const V u = anyPerpendicular(axis), w = cross(axis, u);
    double a = 0, b = 0, d = 0, r0 = 0, r1 = 0;
    const auto line = [&](const Tri& t, double& px, double& py, double& mx, double& my) {
        // A facet normal passes through the axis from the middle of its chord. On a strip
        // triangle that is the middle of the edge that crosses the strip.
        V mid = (t.p[0] + t.p[1] + t.p[2]) * (1.0 / 3.0);
        double widest = -1;
        for (int k = 0; k < 3; ++k) {
            const V e = t.p[(k + 1) % 3] - t.p[k];
            const double across = length(e - axis * dot(e, axis));
            const double along = std::fabs(dot(e, axis));
            if (across - along > widest) {
                widest = across - along;
                mid = (t.p[(k + 1) % 3] + t.p[k]) * 0.5;
            }
        }
        px = dot(mid, u);
        py = dot(mid, w);
        const double nx = dot(t.n, u), ny = dot(t.n, w), l = std::hypot(nx, ny);
        if (l < 1e-6) return false;
        mx = -ny / l;
        my = nx / l;
        return true;
    };
    for (const Tri& t : tris) {
        double px, py, mx, my;
        if (!line(t, px, py, mx, my)) return false;
        const double s = mx * px + my * py;
        a += t.area * mx * mx;
        b += t.area * mx * my;
        d += t.area * my * my;
        r0 += t.area * mx * s;
        r1 += t.area * my * s;
    }
    const double det = a * d - b * b;
    if (std::fabs(det) < 1e-9 * (a + d) * (a + d)) return false;
    const double cx = (d * r0 - b * r1) / det, cy = (a * r1 - b * r0) / det;
    centre = u * cx + w * cy;
    double radius = 0;
    for (const Tri& t : tris)
        for (const V& p : t.p) radius = std::max(radius, std::hypot(dot(p, u) - cx, dot(p, w) - cy));
    for (const Tri& t : tris) {
        double px, py, mx, my;
        line(t, px, py, mx, my);
        if (std::fabs(mx * (px - cx) + my * (py - cy)) > 0.03 * radius) return false;
    }
    return true;
}

void sampleRevolved(const std::vector<Tri>& tris, V axis, V centre, std::vector<Hit>& out) {
    // The same axis direction and start angle for both halves of a split bore, so that their
    // rings line up.
    const double big = std::max({std::fabs(axis.x), std::fabs(axis.y), std::fabs(axis.z)});
    const double lead = std::fabs(axis.x) > 0.999 * big   ? axis.x
                        : std::fabs(axis.y) > 0.999 * big ? axis.y
                                                          : axis.z;
    if (lead < 0) axis = axis * -1.0;
    const V u = anyPerpendicular(axis), w = cross(axis, u);
    double lo = DBL_MAX, hi = -DBL_MAX, radius = 0;
    for (const Tri& t : tris)
        for (const V& p : t.p) {
            const double h = dot(p, axis);
            lo = std::min(lo, h);
            hi = std::max(hi, h);
            radius = std::max(radius, length(p - centre - axis * h));
        }
    constexpr double kTau = 6.283185307179586;
    // A narrow blend face needs finer steps to get any.
    for (int around : {12, 36, 144}) {
        out.clear();
        const int rows = std::clamp(int((hi - lo) / (radius * kTau / 12) + 0.5), 1, 3);
        for (int j = 0; j < rows; ++j)
            for (int i = 0; i < around; ++i) {
                const double t = kTau * (i + 0.5) / around;
                Hit hit;
                if (castOnFace(tris, centre + axis * (lo + (hi - lo) * (j + 0.5) / rows),
                               u * std::cos(t) + w * std::sin(t), hit))
                    out.push_back(hit);
            }
        if (out.size() >= 3) return;
    }
}

void sampleSpread(const std::vector<Tri>& tris, std::vector<Hit>& out) {
    // Candidates at the middles of repeatedly quartered triangles, then farthest-point picks.
    double total = 0;
    for (const Tri& t : tris) total += t.area;
    std::vector<Hit> pool;
    const size_t stride = std::max<size_t>(1, tris.size() / 2000);
    for (size_t i = 0; i < tris.size(); i += stride) {
        const Tri& t = tris[i];
        const int n = std::clamp(int(std::ceil(std::sqrt(256 * t.area / total))), 1, 16);
        for (int a = 0; a < n; ++a)
            for (int b = 0; a + b < n; ++b) {
                const double x = (a + 1.0 / 3) / n, y = (b + 1.0 / 3) / n;
                pool.push_back({t.p[0] * (1 - x - y) + t.p[1] * x + t.p[2] * y, t.n});
            }
    }
    V mean;
    for (const Hit& h : pool) mean = mean + h.p * (1.0 / pool.size());
    std::vector<double> gap(pool.size(), DBL_MAX);
    size_t next = 0;
    for (size_t i = 1; i < pool.size(); ++i)
        if (length(pool[i].p - mean) < length(pool[next].p - mean)) next = i;
    while (out.size() < std::min<size_t>(12, pool.size())) {
        out.push_back(pool[next]);
        for (size_t i = 0; i < pool.size(); ++i)
            gap[i] = std::min(gap[i], length(pool[i].p - out.back().p));
        next = size_t(std::max_element(gap.begin(), gap.end()) - gap.begin());
        if (!(gap[next] > 0)) break;
    }
}

}  // namespace

FaceSamples sampleFace(const DocMesh& doc, uint32_t bodyId, uint32_t faceId) {
    FaceSamples result;
    const auto body = std::find_if(doc.bodies.begin(), doc.bodies.end(),
                                   [&](const BodyMesh& b) { return b.body_id == bodyId; });
    if (body == doc.bodies.end()) return result;
    const auto face = std::find_if(body->faces.begin(), body->faces.end(),
                                   [&](const FaceRange& f) { return f.face_id == faceId; });
    if (face == body->faces.end()) return result;
    const std::vector<Tri> tris = faceTriangles(*body, *face);
    if (tris.empty()) return result;

    std::vector<Hit> hits;
    const bool flat = std::all_of(tris.begin(), tris.end(),
                                  [&](const Tri& t) { return dot(t.n, tris[0].n) > 0.9999; });
    V axis, centre;
    if (flat) sampleFlat(tris, tris[0].n, hits);
    else if (revolvedAxis(tris, axis, centre)) sampleRevolved(tris, axis, centre, hits);
    if (hits.empty()) sampleSpread(tris, hits);

    double spacing = DBL_MAX;
    for (size_t i = 0; i < hits.size(); ++i)
        for (size_t j = 0; j < i; ++j) spacing = std::min(spacing, length(hits[i].p - hits[j].p));
    result.spacing = spacing < DBL_MAX ? float(spacing) : 0.0f;

    double size = 0;
    for (const Tri& t : tris)
        for (const V& p : t.p) size = std::max(size, length(p - tris[0].p[0]));
    std::vector<double> clear(hits.size(), DBL_MAX);
    for (const FaceRange& f : body->faces)
        for (const Tri& t : faceTriangles(*body, f))
            for (size_t i = 0; i < hits.size(); ++i) {
                const double s = rayHit(t, hits[i].p, hits[i].n);
                if (s > 1e-4 * size) clear[i] = std::min(clear[i], s);
            }
    for (size_t i = 0; i < hits.size(); ++i) {
        const Hit& h = hits[i];
        result.points.push_back({{float(h.p.x), float(h.p.y), float(h.p.z)},
                                 {float(h.n.x), float(h.n.y), float(h.n.z)},
                                 clear[i] < FLT_MAX ? float(clear[i]) : FLT_MAX});
    }
    return result;
}

namespace {

double distanceTo(const Tri& t, V p) {
    const double off = dot(p - t.p[0], t.n);
    const V flat = p - t.n * off;
    bool inside = true;
    double edge = DBL_MAX;
    for (int k = 0; k < 3; ++k) {
        const V a = t.p[k], e = t.p[(k + 1) % 3] - a;
        inside = inside && dot(cross(e, flat - a), t.n) >= 0;
        const double s = std::clamp(dot(p - a, e) / dot(e, e), 0.0, 1.0);
        edge = std::min(edge, length(p - a - e * s));
    }
    return inside ? std::fabs(off) : edge;
}

struct Box {
    double lo[3] = {DBL_MAX, DBL_MAX, DBL_MAX}, hi[3] = {-DBL_MAX, -DBL_MAX, -DBL_MAX};
    void add(V p) {
        const double c[3] = {p.x, p.y, p.z};
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], c[k]);
            hi[k] = std::max(hi[k], c[k]);
        }
    }
    bool near(const Box& o, double gap) const {
        for (int k = 0; k < 3; ++k)
            if (lo[k] > o.hi[k] + gap || o.lo[k] > hi[k] + gap) return false;
        return true;
    }
};

}  // namespace

FaceSamples touchingPoints(const DocMesh& doc, uint32_t bodyA, uint32_t bodyB, float gap) {
    FaceSamples out;
    struct Face {
        uint32_t id;
        std::vector<Tri> tris;
        Box box;
    };
    const auto facesOf = [&](uint32_t id) {
        std::vector<Face> faces;
        for (const BodyMesh& b : doc.bodies)
            if (b.body_id == id)
                for (const FaceRange& f : b.faces) {
                    Face face{f.face_id, faceTriangles(b, f), {}};
                    for (const Tri& t : face.tris)
                        for (const V& p : t.p) face.box.add(p);
                    if (!face.tris.empty()) faces.push_back(std::move(face));
                }
        return faces;
    };
    const std::vector<Face> sides[2] = {facesOf(bodyA), facesOf(bodyB)};
    const uint32_t ids[2] = {bodyA, bodyB};
    for (int side = 0; side < 2; ++side)
        for (const Face& face : sides[side]) {
            std::vector<const Face*> close;
            for (const Face& other : sides[1 - side])
                if (face.box.near(other.box, gap)) close.push_back(&other);
            if (close.empty()) continue;
            for (const FaceSample& at : sampleFace(doc, ids[side], face.id).points) {
                const V p{at.point[0], at.point[1], at.point[2]};
                const V n{at.normal[0], at.normal[1], at.normal[2]};
                const bool touches = std::any_of(close.begin(), close.end(), [&](const Face* f) {
                    return std::any_of(f->tris.begin(), f->tris.end(), [&](const Tri& t) {
                        return dot(t.n, n) < -0.5 && distanceTo(t, p) <= gap;
                    });
                });
                if (touches) out.points.push_back(at);
            }
        }
    double spacing = DBL_MAX;
    // Both sides sample the same area: keep points that are clear of each other.
    std::vector<FaceSample> kept;
    double size = 0;
    for (const FaceSample& a : out.points)
        for (const FaceSample& b : out.points)
            size = std::max(size, std::hypot(std::hypot(double(a.point[0]) - b.point[0],
                                                        double(a.point[1]) - b.point[1]),
                                             double(a.point[2]) - b.point[2]));
    for (const FaceSample& a : out.points) {
        double nearest = DBL_MAX;
        for (const FaceSample& b : kept)
            nearest = std::min(nearest, std::hypot(std::hypot(double(a.point[0]) - b.point[0],
                                                              double(a.point[1]) - b.point[1]),
                                                   double(a.point[2]) - b.point[2]));
        if (nearest < 0.2 * size) continue;
        kept.push_back(a);
        kept.back().clearance = FLT_MAX;
        spacing = std::min(spacing, nearest);
    }
    out.points = std::move(kept);
    out.spacing = spacing < DBL_MAX ? float(spacing) : 0.0f;
    return out;
}

}  // namespace render
