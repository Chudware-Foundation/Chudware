#include "render/result_shape.h"
#include "render/scalar_probe.h"
#include "result_ramp.h"

#include <cmath>
#include <cstdio>

#define CHECK(test) do { if (!(test)) { std::fprintf(stderr, "Failed: %s\n", #test); return 1; } } while (0)

// Largest channel difference between two colours once each is scaled to the same brightness: what
// is left to tell them apart on a face that lighting darkens.
static float hueGap(const float a[3], const float b[3]) {
    const float ma = std::fmax(a[0], std::fmax(a[1], a[2])), mb = std::fmax(b[0], std::fmax(b[1], b[2]));
    float gap = 0.0f;
    for (int c = 0; c < 3; ++c) gap = std::fmax(gap, std::fabs(a[c] / ma - b[c] / mb));
    return gap;
}

static int safetyColours() {
    result_ramp::Display fos{true, true, 0.0f, 5.0f};
    fos.failBelow = 1.0f;
    float fail[3], other[3];
    result_ramp::color(fos, 0.0f, 0, 5, fail);
    for (float v : {0.5f, 0.87f, 0.9999f}) {
        result_ramp::color(fos, v, 0, 5, other);
        CHECK(other[0] == fail[0] && other[1] == fail[1] && other[2] == fail[2]);
    }
    for (float v = 1.0f; v <= 15.0f; v += 0.01f) {  // no value that holds looks like a failure
        result_ramp::color(fos, v, 0, 5, other);
        CHECK(hueGap(fail, other) > 0.3f);
    }
    float two[3], three[3], five[3], fifteen[3], bottom[3];
    result_ramp::color(fos, 1.0f, 0, 5, other);
    result_ramp::color(fos, 2.0f, 0, 5, two);
    result_ramp::color(fos, 3.0f, 0, 5, three);
    result_ramp::color(fos, 5.0f, 0, 5, five);
    result_ramp::color(fos, 15.0f, 0, 5, fifteen);
    CHECK(hueGap(other, two) > 0.3f && hueGap(two, three) > 0.3f && hueGap(three, five) > 0.3f);
    CHECK(five[2] == fifteen[2] && five[0] == fifteen[0]);
    // Without a limit the ramp is unchanged, either way round.
    result_ramp::color({}, 3.0f, 2, 6, other);
    result_ramp::sample(0.25f, bottom);
    CHECK(other[0] == bottom[0] && other[1] == bottom[1] && other[2] == bottom[2]);
    result_ramp::color({true}, 9.0f, 2, 6, other);
    result_ramp::sample(0.0f, bottom);
    CHECK(other[2] == bottom[2]);
    return 0;
}

// How a colour looks to someone without red (0) or green (1) cones: Machado, Oliveira and Fernandes
// 2009, severity 1, in linear light. Returns the linear RGB and its brightness.
static float seenWithout(int cone, const float srgb[3], float out[3]) {
    static const float kSim[2][9] = {
        {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
        {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f}};
    float lin[3];
    for (int c = 0; c < 3; ++c)
        lin[c] = srgb[c] <= 0.04045f ? srgb[c] / 12.92f : std::pow((srgb[c] + 0.055f) / 1.055f, 2.4f);
    for (int c = 0; c < 3; ++c) {
        const float* m = kSim[cone] + 3 * c;
        out[c] = std::fmin(1.0f, std::fmax(0.0f, m[0] * lin[0] + m[1] * lin[1] + m[2] * lin[2]));
    }
    return 0.2126f * out[0] + 0.7152f * out[1] + 0.0722f * out[2];
}

// True when the colours of the ramp in use get brighter all the way for that person, so no two values
// look alike.
static bool ordered(int cone) {
    float last = -1.0f;
    for (int i = 0; i <= 100; ++i) {
        float rgb[3], seen[3];
        result_ramp::sample(i / 100.0f, rgb);
        const float light = seenWithout(cone, rgb, seen);
        if (light <= last) return false;
        last = light;
    }
    return true;
}

static int colorBlindScale() {
    CHECK(!ordered(0) && !ordered(1));  // the usual rainbow is not
    result_ramp::colorBlind = true;
    CHECK(ordered(0) && ordered(1));
    // A failed safety factor still stands apart from every value that holds.
    result_ramp::Display fos{true, true, 0.0f, 5.0f};
    fos.failBelow = 1.0f;
    float fail[3], other[3], seenFail[3], seen[3];
    result_ramp::color(fos, 0.5f, 0, 5, fail);
    for (int cone = 0; cone < 2; ++cone) {
        seenWithout(cone, fail, seenFail);
        for (float v = 1.0f; v <= 15.0f; v += 0.05f) {
            result_ramp::color(fos, v, 0, 5, other);
            seenWithout(cone, other, seen);
            float gap = 0.0f;
            for (int c = 0; c < 3; ++c)
                gap = std::fmax(gap, std::fabs(std::cbrt(seen[c]) - std::cbrt(seenFail[c])));
            CHECK(gap > 0.2f);
        }
    }
    result_ramp::colorBlind = false;
    return 0;
}

int main() {
    if (colorBlindScale()) return 1;
    CHECK(safetyColours() == 0);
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
