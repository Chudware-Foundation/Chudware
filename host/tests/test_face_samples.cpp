// Boundary-condition glyphs: every point stands on its own face, with the normal at that point.
#include "render/face_samples.h"

#include <cfloat>
#include <cmath>
#include <cstdio>
#include <functional>

namespace {

int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

constexpr double kTau = 6.283185307179586;
using P = std::array<double, 3>;

// One body whose faces are added one at a time as grids of quads.
struct Builder {
    render::DocMesh doc;
    Builder() {
        doc.bodies.emplace_back();
        doc.bodies[0].body_id = 1;
    }
    // at(i, j) over [0, nu] x [0, nv]; `keep` drops cells, `flip` turns the face over.
    uint32_t grid(int nu, int nv, const std::function<P(int, int)>& at, bool flip = false,
                  const std::function<bool(int, int)>& keep = {}) {
        render::BodyMesh& b = doc.bodies[0];
        render::FaceRange f{};
        f.face_id = uint32_t(b.faces.size() + 1);
        f.first_tri = uint32_t(b.idx.size() / 3);
        const auto tri = [&](P p, P q, P r) {
            for (const P& v : {p, flip ? r : q, flip ? q : r}) {
                b.idx.push_back(uint32_t(b.pos.size() / 3));
                for (double c : v) b.pos.push_back(float(c));
            }
        };
        for (int i = 0; i < nu; ++i)
            for (int j = 0; j < nv; ++j) {
                if (keep && !keep(i, j)) continue;
                tri(at(i, j), at(i + 1, j), at(i + 1, j + 1));
                tri(at(i, j), at(i + 1, j + 1), at(i, j + 1));
            }
        f.tri_count = uint32_t(b.idx.size() / 3) - f.first_tri;
        b.faces.push_back(f);
        return f.face_id;
    }
    // Wall about the z axis through (cx, cy); a bore's outward normal faces the axis.
    uint32_t wall(double r0, double r1, double h, double from, double to, bool bore,
                  double cx = 0, double cy = 0, int n = 48) {
        return grid(n, 1, [=](int i, int j) -> P {
            const double t = from + (to - from) * i / n, r = j ? r1 : r0;
            return {cx + r * std::cos(t), cy + r * std::sin(t), j * h};
        }, bore);
    }
};

double radial(const render::FaceSample& s, double cx, double cy) {
    const double x = s.point[0] - cx, y = s.point[1] - cy;
    return (s.normal[0] * x + s.normal[1] * y) / std::hypot(x, y);
}

void testBore() {
    Builder b;
    const uint32_t f = b.wall(10, 10, 20, 0, kTau, true, 30, -5);
    const auto s = render::sampleFace(b.doc, 1, f);
    CHECK(s.points.size() >= 12);
    CHECK(s.spacing > 1);
    double sx = 0, sy = 0;
    for (const auto& p : s.points) {
        CHECK(std::fabs(std::hypot(p.point[0] - 30, p.point[1] + 5) - 10) < 0.05);
        CHECK(p.point[2] > 0 && p.point[2] < 20);
        CHECK(radial(p, 30, -5) < -0.99);   // towards the axis
        CHECK(std::fabs(p.clearance - 20) < 0.2);
        sx += p.normal[0];
        sy += p.normal[1];
    }
    CHECK(std::hypot(sx, sy) < 0.05 * double(s.points.size()));   // all the way round
}

void testHalfBoreAndBoss() {
    Builder b;
    const uint32_t half = b.wall(10, 10, 5, 0, kTau / 2, true);
    const uint32_t boss = b.wall(4, 4, 30, 0, kTau, false, 100, 0);
    const auto h = render::sampleFace(b.doc, 1, half);
    CHECK(h.points.size() >= 5);
    for (const auto& p : h.points) {
        CHECK(p.point[1] > 0);
        CHECK(radial(p, 0, 0) < -0.99);
    }
    for (const auto& p : render::sampleFace(b.doc, 1, boss).points) {
        CHECK(radial(p, 100, 0) > 0.99);
        // Only the arrows that face the half bore meet anything.
        CHECK(p.clearance > 50);
    }
}

void testCoarseHalfBore() {
    Builder b;
    const uint32_t f = b.wall(10, 10, 20, 0, kTau / 2, true, 0, 0, 2);
    const auto s = render::sampleFace(b.doc, 1, f);
    CHECK(s.points.size() >= 3);
    for (const auto& p : s.points) CHECK(radial(p, 0, 0) < -0.7);
}

void testCone() {
    Builder b;
    const uint32_t f = b.wall(5, 15, 10, 0, kTau, false);   // widens upwards: normals tilt down
    const auto s = render::sampleFace(b.doc, 1, f);
    CHECK(s.points.size() >= 12);
    for (const auto& p : s.points) {
        CHECK(std::fabs(radial(p, 0, 0) - std::sqrt(0.5)) < 0.02);
        CHECK(std::fabs(p.normal[2] + std::sqrt(0.5)) < 0.02);
    }
}

void testSphere() {
    Builder b;
    const uint32_t f = b.grid(32, 16, [](int i, int j) -> P {
        const double t = kTau * i / 32, v = kTau / 2 * j / 16 - kTau / 4;
        return {8 * std::cos(v) * std::cos(t), 8 * std::cos(v) * std::sin(t), 8 * std::sin(v)};
    });
    const auto s = render::sampleFace(b.doc, 1, f);
    CHECK(s.points.size() == 12);
    for (const auto& p : s.points) {
        const double d = p.point[0] * p.normal[0] + p.point[1] * p.normal[1] +
                         p.point[2] * p.normal[2];
        CHECK(d > 0.97 * 8);
        CHECK(p.clearance == FLT_MAX);
    }
}

void testFlatWithHole() {
    Builder b;
    // 30 x 30 plate with the middle 10 x 10 open: the averaged centre would float in the hole.
    const uint32_t f = b.grid(6, 6, [](int i, int j) -> P { return {i * 5.0, j * 5.0, 2}; }, false,
                              [](int i, int j) { return i < 2 || i > 3 || j < 2 || j > 3; });
    const auto s = render::sampleFace(b.doc, 1, f);
    CHECK(s.points.size() == 8);
    for (const auto& p : s.points) {
        CHECK(p.normal[2] > 0.999f);
        CHECK(std::fabs(p.point[2] - 2) < 1e-4);
        CHECK(!(p.point[0] > 10 && p.point[0] < 20 && p.point[1] > 10 && p.point[1] < 20));
    }
}

void testFilletAndMissing() {
    Builder b;
    const uint32_t f = b.wall(1, 1, 60, 0, kTau / 4, false, 0, 0, 6);
    const auto s = render::sampleFace(b.doc, 1, f);
    CHECK(s.points.size() >= 3);
    for (const auto& p : s.points) CHECK(radial(p, 0, 0) > 0.98);
    CHECK(render::sampleFace(b.doc, 1, 99).points.empty());
    CHECK(render::sampleFace(b.doc, 7, f).points.empty());
    CHECK(render::sampleFace(render::DocMesh{}, 1, 1).points.empty());
}

}  // namespace

int main() {
    testBore();
    testHalfBoreAndBoss();
    testCoarseHalfBore();
    testCone();
    testSphere();
    testFlatWithHole();
    testFilletAndMissing();
    std::printf(failures ? "%d FAILED\n" : "face samples: all passed\n", failures);
    return failures ? 1 : 0;
}
