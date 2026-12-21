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
    return 0;
}
