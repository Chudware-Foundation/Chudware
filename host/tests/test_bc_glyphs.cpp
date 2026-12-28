// The signs of boundary conditions point the way the condition acts, look different per kind, and
// their callouts never cover each other.
#include "render/bc_glyphs.h"
#include "ui/callout_layout.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <set>

using namespace render;

namespace {

int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);   \
            ++failures;                                                   \
        }                                                                 \
    } while (0)

using P = std::array<float, 3>;

struct Extent {
    P lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
};
Extent extentOf(const std::vector<float>& xyz) {
    Extent e;
    for (size_t i = 0; i < xyz.size(); ++i) {
        e.lo[i % 3] = std::min(e.lo[i % 3], xyz[i]);
        e.hi[i % 3] = std::max(e.hi[i % 3], xyz[i]);
    }
    return e;
}

// The first corner of an arrow head's first triangle is its point.
P tipOf(const BcGeometry& g) { return {g.tris[0], g.tris[1], g.tris[2]}; }

FaceSample up(float x = 0, float y = 0, float z = 0) { return {{x, y, z}, {0, 0, 1}, FLT_MAX}; }

BcSign sign(BcKind kind) {
    BcSign s;
    s.kind = kind;
    s.vec = {0, 0, -1};
    return s;
}

void testArrows() {
    // Pressure pushes: the head touches the face and the shaft stands outside the part.
    BcGeometry in, out;
    BcSign s = sign(BcKind::Pressure);
    appendBcSign(in, s, up(), 1, 5);
    CHECK(std::fabs(tipOf(in)[2]) < 1e-5f);
    CHECK(extentOf(in.segs).lo[2] >= -1e-5f);
    s.outward = true;
    appendBcSign(out, s, up(), 1, 5);
    CHECK(std::fabs(tipOf(out)[2] - 5.0f) < 1e-5f);

    // A force that pushes ends at the face, one that pulls starts there, and a slanted one keeps its
    // own direction.
    FaceSamples face;
    face.points = {up(0, 0), up(10, 0)};
    face.spacing = 10;
    BcGeometry push, pull, slant;
    s = sign(BcKind::Force);
    appendBcFace(push, s, face, 5);
    CHECK(std::fabs(tipOf(push)[2]) < 1e-5f && extentOf(push.segs).lo[2] >= -1e-5f);
    s.vec = {0, 0, 200};
    appendBcFace(pull, s, face, 5);
    CHECK(std::fabs(tipOf(pull)[2] - 5.0f) < 1e-4f);
    s.vec = {3, 0, -4};
    appendBcFace(slant, s, face, 5);
    const P tail{slant.segs[0], slant.segs[1], slant.segs[2]}, tip = tipOf(slant);
    CHECK(std::fabs((tip[0] - tail[0]) / 5.0f - 0.6f) < 1e-4f);
    CHECK(std::fabs((tip[2] - tail[2]) / 5.0f + 0.8f) < 1e-4f);

    // Half the load, a shorter arrow; a load that reverses is drawn both ways.
    BcGeometry weak, both;
    s.vec = {0, 0, 1};
    appendBcFace(weak, s, face, 5, 0.5f);
    CHECK(tipOf(weak)[2] < tipOf(pull)[2] && tipOf(weak)[2] > 0.4f * tipOf(pull)[2]);
    s.alternating = true;
    appendBcFace(both, s, face, 5);
    CHECK(both.tris.size() == 2 * pull.tris.size());

    // Heat that enters points at the face, heat that leaves points away.
    BcGeometry heatIn, heatOut;
    s = sign(BcKind::HeatFlux);
    appendBcSign(heatIn, s, up(), 1, 5);
    s.outward = true;
    appendBcSign(heatOut, s, up(), 1, 5);
    CHECK(std::fabs(tipOf(heatIn)[2]) < 1e-5f && std::fabs(tipOf(heatOut)[2] - 5.0f) < 1e-5f);

    // In a bore an arrow stops short of the far side.
    FaceSamples bore;
    bore.points = {up()};
    bore.points[0].clearance = 6;
    BcGeometry tight;
    appendBcFace(tight, sign(BcKind::Pressure), bore, 50);
    CHECK(extentOf(tight.segs).hi[2] <= 0.4f * 6 + 1e-4f);
}

void testSupports() {
    // Solid marks stand only along held directions; free ones carry the longer hollow arrows.
    for (int axis = 0; axis < 3; ++axis) {
        BcSign s = sign(BcKind::Roller);
        s.held = {false, false, false};
        s.held[size_t(axis)] = true;
        BcGeometry g;
        appendBcSign(g, s, up(), 1, 5);
        const Extent solid = extentOf(g.tris), lines = extentOf(g.segs);
        for (int k = 0; k < 3; ++k) {
            const float reach = std::max(solid.hi[size_t(k)], -solid.lo[size_t(k)]);
            CHECK(k == axis ? reach > 0.8f : reach < 0.4f);
            if (k != axis) CHECK(lines.hi[size_t(k)] > 1.3f && lines.lo[size_t(k)] < -1.1f);
        }
        if (axis == 2) CHECK(solid.lo[2] > 0.0f);  // held from outside the part
    }
    BcGeometry fixed;
    appendBcSign(fixed, sign(BcKind::Fixed), up(), 1, 5);
    const Extent all = extentOf(fixed.tris);
    CHECK(all.hi[0] > 1 && all.lo[0] < -1 && all.hi[1] > 1 && all.lo[1] < -1 && all.hi[2] > 1);
    // A spring stands on the ground outside the part and ends on its surface.
    BcSign s = sign(BcKind::Spring);
    s.held = {false, false, true};
    BcGeometry spring;
    appendBcSign(spring, s, up(), 1, 5);
    CHECK(spring.tris.empty());
    CHECK(extentOf(spring.segs).hi[2] > 1.2f);
}

void testMomentTurnsRightHanded() {
    // About +Z the arrow runs from +x towards +y.
    BcGeometry g;
    appendMoment(g, {0, 0, 0}, {0, 0, 5}, 2);
    const float cross = g.segs[0] * g.segs[4] - g.segs[1] * g.segs[3];
    CHECK(cross > 0);
    BcGeometry back;
    appendMoment(back, {0, 0, 0}, {0, 0, -5}, 2);
    CHECK(back.segs[0] * back.segs[4] - back.segs[1] * back.segs[3] < 0);
}

void testEveryKindHasItsOwnShape() {
    std::set<std::pair<size_t, size_t>> shapes;
    int kinds = 0;
    for (BcKind kind : {BcKind::Fixed, BcKind::Roller, BcKind::Spring, BcKind::Force, BcKind::Pressure, BcKind::Moment,
                        BcKind::Shake, BcKind::Temperature, BcKind::HeatFlux, BcKind::HeatPower,
                        BcKind::Convection, BcKind::Contact, BcKind::Bond, BcKind::Mass,
                        BcKind::Outlet, BcKind::Wall, BcKind::Preserve, BcKind::Exclude}) {
        BcSign s = sign(kind);
        if (kind == BcKind::Roller || kind == BcKind::Spring) s.held = {false, false, true};
        BcGeometry g;
        appendBcSign(g, s, up(), 1, 5);
        CHECK(!g.segs.empty() || !g.tris.empty());
        CHECK(g.segs.size() % 6 == 0 && g.tris.size() % 9 == 0);
        for (const auto* list : {&g.segs, &g.tris})
            CHECK(std::all_of(list->begin(), list->end(), [](float x) { return std::isfinite(x); }));
        shapes.insert({g.segs.size(), g.tris.size()});
        ++kinds;
    }
    CHECK(int(shapes.size()) == kinds);
    // What pushes, what holds and what heats never share a colour.
    CHECK(bcFamily(BcKind::Fixed) != bcFamily(BcKind::Force));
    CHECK(bcFamily(BcKind::Temperature) != bcFamily(BcKind::HeatFlux));
    CHECK(bcFamily(BcKind::Inlet) != bcFamily(BcKind::Outlet));
}

void testBoltAndDashes() {
    BcGeometry g;
    appendBolt(g, {0, 0, 10}, {0, 0, 0}, 4, false);
    const Extent e = extentOf(g.segs);
    CHECK(std::fabs(e.hi[2] - (10 + 0.65f * 4)) < 1e-4f && std::fabs(e.lo[2] + 0.8f * 4) < 1e-4f);
    BcGeometry d;
    appendDashes(d, {0, 0, 0}, {10, 0, 0}, 1);
    CHECK(extentOf(d.segs).lo[0] == 0 && std::fabs(extentOf(d.segs).hi[0] - 10) < 1e-4f);
    CHECK(d.segs.size() == 5 * 6);
}

DocMesh twoBlocks(float gap) {
    DocMesh doc;
    for (uint32_t id = 1; id <= 2; ++id) {
        const float lo[3] = {0, 0, id == 1 ? 0.0f : 10 + gap}, hi[3] = {id == 1 ? 20.0f : 10.0f, 10, lo[2] + 10};
        BodyMesh b;
        b.body_id = id;
        for (int axis = 0; axis < 3; ++axis)
            for (int side = 0; side < 2; ++side) {
                const int u = (axis + 1) % 3, v = (axis + 2) % 3;
                P c[4];
                for (int i = 0; i < 4; ++i) {
                    c[i][size_t(axis)] = side ? hi[axis] : lo[axis];
                    c[i][size_t(u)] = i == 1 || i == 2 ? hi[u] : lo[u];
                    c[i][size_t(v)] = i >= 2 ? hi[v] : lo[v];
                }
                FaceRange f{};
                f.face_id = uint32_t(b.faces.size() + 1);
                f.first_tri = uint32_t(b.idx.size() / 3);
                f.tri_count = 2;
                for (int i : side ? std::initializer_list<int>{0, 1, 2, 0, 2, 3}
                                  : std::initializer_list<int>{0, 2, 1, 0, 3, 2}) {
                    b.idx.push_back(uint32_t(b.pos.size() / 3));
                    b.pos.insert(b.pos.end(), c[i].begin(), c[i].end());
                }
                b.faces.push_back(f);
            }
        doc.bodies.push_back(std::move(b));
    }
    return doc;
}

void testMassShowsItsBox() {
    BcGeometry point, box;
    appendMass(point, {1, 2, 3}, 0.5f);
    appendMass(box, {1, 2, 3}, 0.5f, {10, 20, 30});
    CHECK(box.tris == point.tris);
    CHECK(box.segs.size() == point.segs.size() + 12 * 6);  // the edges
    for (int k = 0; k < 3; ++k) {
        float lo = 1e9f, hi = -1e9f;
        for (size_t i = k; i < box.segs.size(); i += 3) lo = std::min(lo, box.segs[i]), hi = std::max(hi, box.segs[i]);
        CHECK(std::abs(lo - (float(k + 1) - 5.0f * float(k + 1))) < 1e-4f && std::abs(hi - (float(k + 1) + 5.0f * float(k + 1))) < 1e-4f);
    }
}

void testTouching() {
    const FaceSamples meet = touchingPoints(twoBlocks(0), 1, 2, 0.05f);
    CHECK(!meet.points.empty());
    for (const auto& p : meet.points) {
        CHECK(std::fabs(p.point[2] - 10) < 1e-4f);
        CHECK(p.point[0] <= 10.05f);  // the upper block covers half of the lower one
    }
    CHECK(touchingPoints(twoBlocks(1), 1, 2, 0.5f).points.empty());
    CHECK(!touchingPoints(twoBlocks(1), 1, 2, 1.5f).points.empty());
}

void testCallouts() {
    const ui::LayoutBox view{0, 0, 800, 600}, legend{700, 300, 800, 600};
    std::vector<ui::Callout> items;
    for (int i = 0; i < 9; ++i) {
        ui::Callout c;
        c.x = 300 + 12.0f * i;
        c.y = 280 + 5.0f * (i % 3);
        c.dirX = i % 2 ? 1.0f : -1.0f;
        c.dirY = 0.3f * (i - 4);
        c.width = 150;
        c.height = 24;
        items.push_back(c);
    }
    ui::placeCallouts(items, view, {legend}, 40, 6);
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& box = items[i].box;
        CHECK(items[i].placed);
        CHECK(box.x0 >= view.x0 && box.y0 >= view.y0 && box.x1 <= view.x1 && box.y1 <= view.y1);
        CHECK(!box.overlaps(legend));
        for (size_t j = 0; j < i; ++j) CHECK(!box.overlaps(items[j].box));
    }
    // No room at all: left out rather than drawn over something.
    std::vector<ui::Callout> none(1);
    none[0].width = 900;
    none[0].height = 20;
    ui::placeCallouts(none, view, {}, 40, 6);
    CHECK(!none[0].placed);
}

}  // namespace

int main() {
    testArrows();
    testSupports();
    testMomentTurnsRightHanded();
    testEveryKindHasItsOwnShape();
    testBoltAndDashes();
    testMassShowsItsBox();
    testTouching();
    testCallouts();
    std::printf(failures ? "%d FAILED\n" : "boundary-condition signs: all passed\n", failures);
    return failures ? 1 : 0;
}
