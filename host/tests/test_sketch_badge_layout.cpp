// test_sketch_badge_layout.cpp — ctest for ui::sketchbadge (host/src/ui/sketch_badge_layout.*).
//
// Regression under test (2026-12-21): relation badges only kept clear of each other, so they sat on
// the sketch's lines, axes and corner points and hid what the user was trying to pick.

#include "ui/sketch_badge_layout.h"

#include <chrono>
#include <cmath>
#include <cstdio>

using namespace ui::sketchbadge;

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static const Metrics M;
static const ImVec2 kLo(0, 0), kHi(1000, 800);

static bool covers(const Badge& b, ImVec2 a, ImVec2 c) {
    for (int i = 0; i <= 4000; ++i) {
        const float x = a.x + (c.x - a.x) * i / 4000.0f, y = a.y + (c.y - a.y) * i / 4000.0f;
        if (std::fabs(x - b.pos.x) < M.side / 2 && std::fabs(y - b.pos.y) < M.side / 2) return true;
    }
    return false;
}

static void checkClean(const std::vector<Badge>& badges, const Obstacles& o) {
    for (size_t i = 0; i < badges.size(); ++i) {
        if (!badges[i].clear) continue;
        for (size_t s = 0; s + 1 < o.segments.size(); s += 2)
            CHECK(!covers(badges[i], o.segments[s], o.segments[s + 1]));
        for (size_t j = i + 1; j < badges.size(); ++j)
            CHECK(!badges[j].clear || std::fabs(badges[i].pos.x - badges[j].pos.x) >= M.side ||
                  std::fabs(badges[i].pos.y - badges[j].pos.y) >= M.side);
    }
}

// The reported sketch: a rectangle with a diagonal, both axes through the edge midpoints, badges
// on every edge and corner and three on the origin.
static void reportedSketch() {
    const ImVec2 a(100, 100), b(900, 100), c(900, 700), d(100, 700), mid(500, 400);
    Obstacles o;
    o.segments = {a, b, b, c, c, d, d, a, d, b, ImVec2(500, 0), ImVec2(500, 800),
                  ImVec2(0, 400), ImVec2(1000, 400)};
    std::vector<Badge> badges;
    auto edge = [&](ImVec2 p, ImVec2 along, ImVec2 out) {
        Badge x;
        for (float t : {0.0f, 20.0f, -20.0f})
            x.sites.push_back({ImVec2(p.x + along.x * t, p.y + along.y * t), out});
        badges.push_back(x);
    };
    edge({500, 100}, {1, 0}, {0, -1});
    edge({900, 400}, {0, 1}, {1, 0});
    edge({500, 700}, {1, 0}, {0, 1});
    edge({100, 400}, {0, 1}, {-1, 0});
    for (ImVec2 p : {a, b, b, c, d, d, mid, mid, mid}) {
        Badge x;
        x.sites = {{p}};
        badges.push_back(x);
    }
    place(badges, o, M, kLo, kHi);
    for (const auto& x : badges) CHECK(x.clear);
    checkClean(badges, o);
    // An edge badge slides along its line instead of drifting away from it.
    CHECK(std::fabs(badges[0].pos.y - 100) < M.side + M.clearance);
    CHECK(!badges[0].leader);
    // The three on the origin form one row.
    CHECK(badges[10].pos.y == badges[11].pos.y && badges[11].pos.y == badges[12].pos.y);
    CHECK(std::fabs(badges[11].pos.x - badges[10].pos.x - M.side - M.gap) < 1e-3f);
}

static void crowdedAndHidden() {
    // A hatch tighter than a badge leaves no room anywhere: nothing may be drawn over it.
    Obstacles hatch;
    for (int y = 0; y <= 800; y += 10) {
        hatch.segments.push_back(ImVec2(0, float(y)));
        hatch.segments.push_back(ImVec2(1000, float(y)));
    }
    std::vector<Badge> badges(1);
    badges[0].sites = {{ImVec2(500, 400), ImVec2(0, -1)}};
    place(badges, hatch, M, kLo, kHi);
    CHECK(!badges[0].clear);
    // Off-screen geometry gets no badge; a quiet badge yields the good spot to a normal one.
    badges.assign(3, {});
    badges[0].sites = {{ImVec2(-300, 400)}};
    badges[1].sites = {{ImVec2(500, 400)}};
    badges[1].quiet = true;
    badges[2].sites = {{ImVec2(500, 400)}};
    place(badges, {}, M, kLo, kHi);
    CHECK(!badges[0].clear && badges[1].clear && badges[2].clear);
    const auto dist = [](const Badge& b) { return std::hypot(b.pos.x - 500, b.pos.y - 400); };
    CHECK(dist(badges[2]) <= dist(badges[1]) + 1e-3f);
    // Dimension text is an obstacle too.
    Obstacles text;
    text.boxes = {ImVec2(500, 370), ImVec2(560, 395)};
    badges.assign(1, {});
    badges[0].sites = {{ImVec2(500, 400)}};
    place(badges, text, M, kLo, kHi);
    CHECK(badges[0].clear && !(badges[0].pos.x > 492 && badges[0].pos.y < 403));
}

static void reach() {
    CHECK(pointReach(10, 500) == 10);
    // The middle of a short line stays outside both ends' reach.
    CHECK(pointReach(10, 12) < 6);
}

// Re-placed on every frame of a zoom, so it has to stay well inside a frame.
static void large() {
    Obstacles o;
    std::vector<Badge> badges;
    for (int i = 0; i < 2000; ++i) {
        const float x = float(20 + (i % 50) * 19), y = float(20 + (i / 50) * 19);
        o.segments.push_back(ImVec2(x, y));
        o.segments.push_back(ImVec2(x + 12, y));
        Badge b;
        b.sites = {{ImVec2(x + 6, y), ImVec2(0, -1)}};
        badges.push_back(b);
    }
    const auto t0 = std::chrono::steady_clock::now();
    place(badges, o, M, kLo, kHi);
    const double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    std::printf("2000 crowded badges: %.2f ms\n", ms);
    CHECK(ms < 1000);   // generous: catches an accidental all-pairs scan, not a slow machine
}

int main() {
    reportedSketch();
    crowdedAndHidden();
    reach();
    large();
    if (g_failures) { std::printf("%d failure(s)\n", g_failures); return 1; }
    std::printf("OK\n");
    return 0;
}
