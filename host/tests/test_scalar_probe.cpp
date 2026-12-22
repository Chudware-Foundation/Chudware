#include "render/result_shape.h"
#include "render/scalar_probe.h"

#include <cmath>
#include <cstdio>

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "Failed: %s\n", #test); return 1; } } while (0)

int main() {
    // Surface translated +2 mm in x and +1 mm in z by a 2x display exaggeration.
    const std::vector<float> xyz{0,0,0, 1,0,0, 0,1,0}, disp{1,0,.5f, 1,0,.5f, 1,0,.5f};
    const std::vector<float> values{0,4,8};
    const std::vector<uint32_t> indices{0,1,2};
    auto all = [](Vec3) { return true; };
    render::ScalarHit hit;
    const Vec3 eye{2.25f,.5f,3}, dir{0,0,-1};
    render::probeTriangles(xyz, indices, values, disp, 2, eye, dir, all, hit);
    CHECK(hit.value == 5 && hit.distance == 2);
    CHECK(hit.point.x == .25f && hit.point.y == .5f && hit.point.z == 0);
    CHECK(hit.displacement.x == 1 && hit.displacement.z == .5f);

    // Missing data on the nearer triangle occludes a finite value behind it.
    const std::vector<float> front{2,0,2, 3,0,2, 2,1,2};
    render::probeTriangles(front, indices, {0,0,0}, {}, 0, eye, dir,
                           [](Vec3 p) { return p.z <= 1; }, hit);
    CHECK(hit.distance == 2);
    render::probeTriangles(front, {2,1,0}, {0,NAN,0}, {}, 0, eye, dir, all, hit);
    CHECK(hit.distance == 1 && std::isnan(hit.value));
    render::probeTriangles(xyz, indices, values, disp, 2, eye, dir, all, hit);
    CHECK(hit.distance == 1 && std::isnan(hit.value));

    hit = {};
    render::probeTriangles(xyz, indices, values, disp, 0, eye, dir, all, hit);
    render::probeTriangles(front, {0,2,9}, values, {}, 0, eye, dir, all, hit);
    render::probeTriangles(front, {0,0,0}, values, {}, 0, eye, dir, all, hit);
    render::probeTriangles(front, indices, {}, {}, 0, eye, dir, all, hit);
    render::probeTriangles(front, indices, values, {}, 0, eye, {0,0,1}, all, hit);
    CHECK(!std::isfinite(hit.distance));

    // The marked extreme is the real one, across bodies, and missing values never win.
    float best = NAN;
    size_t at = 9;
    CHECK(render::extremeVertex({NAN, 3, 7, 5}, false, best, at) && best == 7 && at == 2);
    CHECK(!render::extremeVertex({6, NAN}, false, best, at) && best == 7 && at == 2);
    best = NAN;
    CHECK(render::extremeVertex({NAN, 3, 7, -5}, true, best, at) && best == -5 && at == 3);
    best = NAN;
    CHECK(!render::extremeVertex({NAN, NAN}, true, best, at));

    // Pure bending of a flat strip, w = x^2: the drawn normals are those of the bent strip,
    // (-2x, 0, 1) normalized, not the flat strip's (0, 0, 1).
    std::vector<float> strip, bend;
    std::vector<uint32_t> tris;
    const int n = 40;
    for (int i = 0; i <= n; ++i)
        for (float y : {0.f, 1.f}) {
            const float x = float(i) / n;
            strip.insert(strip.end(), {x, y, 0});
            bend.insert(bend.end(), {0, 0, x * x * .5f});
            if (i < n && y == 0) {
                const uint32_t a = uint32_t(i) * 2;
                tris.insert(tris.end(), {a, a + 2, a + 3, a, a + 3, a + 1});
            }
        }
    const auto bent = render::deformedShape(strip, bend, tris, 2);
    for (size_t v = 2; v + 2 < strip.size() / 3; ++v) {
        const float x = strip[v * 3], len = std::sqrt(4 * x * x + 1);
        CHECK(std::fabs(bent.pos[v * 3 + 2] - x * x) < 1e-6f);
        CHECK(std::fabs(bent.nrm[v * 3] + 2 * x / len) < 0.02f);
        CHECK(std::fabs(bent.nrm[v * 3 + 2] - 1 / len) < 0.02f);
    }
    const auto flat = render::deformedShape(strip, bend, tris, 0);
    for (size_t v = 0; v < strip.size() / 3; ++v) CHECK(flat.nrm[v * 3 + 2] == 1);
    return 0;
}
