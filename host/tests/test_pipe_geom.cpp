// Pipe joints: where two or three runs meet, the pipes must stop where the elbow, tee or reducer
// starts, and the bend must be tangent to both.
#include "ui/sim/pipe_geom.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <tuple>

using namespace ui::pipescene;

static int failures = 0;
#define CHECK(cond) \
    do { if (!(cond)) { std::printf("FAIL line %d: %s\n", __LINE__, #cond); ++failures; } } while (0)

static bool near(float a, float b, float tol = 0.02f) { return std::fabs(a - b) <= tol; }
static bool near(Point a, Point b, float tol = 0.02f) { return length(a - b) <= tol; }

static RunGeometry run(const char* id, std::vector<Point> path, float od = 60.3f, float radius = 76.2f) {
    RunGeometry r; r.id = id; r.path = std::move(path); r.od = od; r.bendRadius = radius; return r;
}
static FittingGeometry fitting(const char* type, Point at, const char* owner) {
    FittingGeometry f; f.id = "ft1"; f.type = type; f.origin = at; f.runId = owner;
    f.params = nlohmann::json::object(); return f;
}
// Furthest any vertex of the soup reaches along `dir`.
static float reach(const Soup& m, Point dir) {
    float best = -1e30f;
    for (std::size_t i = 0; i < m.xyz.size(); i += 3)
        best = std::max(best, dot({m.xyz[i], m.xyz[i + 1], m.xyz[i + 2]}, dir));
    return best;
}
// Every edge of a closed, consistently wound surface is used once in each direction.
static bool closed(const Soup& m) {
    using Key = std::tuple<int, int, int>;
    std::map<std::pair<Key, Key>, int> edges;
    auto key = [&](std::size_t v) {
        return Key{(int)std::lround(m.xyz[v * 3] * 500), (int)std::lround(m.xyz[v * 3 + 1] * 500),
                   (int)std::lround(m.xyz[v * 3 + 2] * 500)};
    };
    for (std::size_t t = 0; t * 9 < m.xyz.size(); ++t)
        for (int k = 0; k < 3; ++k) ++edges[{key(t * 3 + k), key(t * 3 + (k + 1) % 3)}];
    for (const auto& [e, n] : edges) {
        const auto back = edges.find({e.second, e.first});
        if (back == edges.end() || back->second != n) return false;
    }
    return !edges.empty();
}

// The reported case: a horizontal run and a riser drawn separately, joined by an elbow.
static void separateRunsMeetAtTheElbow() {
    for (int flip = 0; flip < 4; ++flip) {   // whichever way each run was drawn
        std::vector<Point> a{{0, 0, 0}, {0, 500, 0}}, b{{0, 500, 0}, {0, 500, 700}};
        if (flip & 1) std::reverse(a.begin(), a.end());
        if (flip & 2) std::reverse(b.begin(), b.end());
        std::vector<RunGeometry> runs{run("r1", a), run("r2", b)};
        const auto bends = joinRuns(runs, {fitting("elbow", {0, 500, 0}, "r2")});
        CHECK(bends.size() == 1);
        if (bends.size() != 1) return;
        const int ea = flip & 1 ? 0 : 1, eb = flip & 2 ? 1 : 0;
        CHECK(near(runs[0].trim[ea], 76.2f) && near(runs[1].trim[eb], 76.2f));
        CHECK(runs[0].trim[1 - ea] == 0 && runs[1].trim[1 - eb] == 0);
        CHECK(near(bends[0].arc.front(), {0, 423.8f, 0}) && near(bends[0].arc.back(), {0, 500, 76.2f}));
        for (const Point p : bends[0].arc) CHECK(near(length(p - Point{0, 423.8f, 76.2f}), 76.2f));
        Soup pipeA, pipeB, elbow;
        appendRun(pipeA, runs[0], runs[0].od); appendRun(pipeB, runs[1], runs[1].od);
        appendBend(elbow, bends[0], runs);
        CHECK(near(reach(pipeA, {0, 1, 0}), 423.8f));       // no pipe pokes past the bend
        CHECK(near(reach(pipeB, {0, 0, -1}), -76.2f));
        CHECK(reach(elbow, {0, 1, 0}) <= 500 + 30.16f);     // the elbow stays inside the envelope
        CHECK(closed(pipeA) && closed(pipeB) && closed(elbow));
    }
}
static void shortLegsShareWhatThereIs() {
    // 100 mm between two 76.2 mm take-outs: both bends shrink and the leg stays positive.
    std::vector<RunGeometry> runs{run("r1", {{0, 0, 0}, {500, 0, 0}}), run("r2", {{500, 0, 0}, {500, 100, 0}}),
                                  run("r3", {{500, 100, 0}, {900, 100, 0}})};
    const auto bends = joinRuns(runs, {});
    CHECK(bends.size() == 2);
    CHECK(runs[1].trim[0] > 0 && runs[1].trim[0] + runs[1].trim[1] < 100);
    CHECK(near(runs[0].trim[1], runs[1].trim[0]) && near(runs[2].trim[0], runs[1].trim[1]));
    // The same with the second corner inside the run.
    std::vector<RunGeometry> mixed{run("r1", {{0, 0, 0}, {500, 0, 0}}),
                                   run("r2", {{500, 0, 0}, {500, 100, 0}, {900, 100, 0}})};
    joinRuns(mixed, {});
    CHECK(mixed[1].trim[0] > 0 && cornerTrim(mixed[1], 1) > 0);
    CHECK(mixed[1].trim[0] + cornerTrim(mixed[1], 1) < 100);
}
static void straightAndFreeEndsAreUntouched() {
    std::vector<RunGeometry> runs{run("r1", {{0, 0, 0}, {500, 0, 0}}), run("r2", {{500, 0, 0}, {900, 0, 0}})};
    CHECK(joinRuns(runs, {}).empty());
    CHECK(runs[0].trim[1] == 0 && runs[1].trim[0] == 0);
    Soup m; appendRun(m, runs[1], runs[1].od);
    CHECK(near(reach(m, {1, 0, 0}), 900) && closed(m));
}
static void teeAndReducerCutTheirPipes() {
    std::vector<RunGeometry> runs{run("r1", {{0, 0, 0}, {500, 0, 0}}), run("r2", {{500, 0, 0}, {900, 0, 0}}),
                                  run("r3", {{500, 0, 0}, {500, 400, 0}}, 33.4f)};
    CHECK(joinRuns(runs, {fitting("tee", {500, 0, 0}, "r3")}).empty());
    CHECK(near(runs[0].trim[1], 0.85f * 60.3f) && near(runs[2].trim[0], 0.85f * 60.3f));

    // The engine files a tee under its branch pipe; its arms must still reach all three pipes,
    // square, angled or with no two pipes in line.
    for (const Point far : {Point{500, 400, 0}, Point{800, 400, 0}, Point{500, 400, 300}})
        for (const Point along : {Point{900, 0, 0}, Point{800, 0, -300}}) {
            std::vector<RunGeometry> three{run("r1", {{0, 0, 0}, {500, 0, 0}}), run("r2", {{500, 0, 0}, along}),
                                           run("r3", {{500, 0, 0}, far}, 33.4f)};
            auto tee = fitting("tee", {500, 0, 0}, "r3");
            joinRuns(three, {tee});
            CHECK(seatTee(tee, three));
            CHECK(near(tee.od, 60.3f) && near(tee.od2, 33.4f));
            Soup m; appendFitting(m, tee);
            for (int i = 0; i < 3; ++i) {
                const Point d = i == 0 ? Point{-1, 0, 0} : unit(three[i].path[1] - three[i].path[0]);
                CHECK(reach(m, d) >= dot(Point{500, 0, 0}, d) + three[i].trim[i == 0 ? 1 : 0] - 0.02f);
            }
        }

    std::vector<RunGeometry> line{run("r1", {{0, 0, 0}, {500, 0, 0}}), run("r2", {{500, 0, 0}, {900, 0, 0}}, 33.4f)};
    joinRuns(line, {fitting("reducer", {500, 0, 0}, "r1")});
    const float half = 0.65f * 60.3f;
    CHECK(near(line[0].trim[1], half) && near(line[1].trim[0], half));
    auto cone = fitting("reducer", {500, 0, 0}, "r1"); cone.axis = {1, 0, 0}; cone.od = 60.3f; cone.od2 = 33.4f;
    Soup m; appendFitting(m, cone);
    CHECK(near(reach(m, {1, 0, 0}), 500 + half) && near(reach(m, {-1, 0, 0}), -(500 - half)));
}
static void fittingsStayOffBends() {
    std::vector<RunGeometry> runs{run("r1", {{0, 0, 0}, {500, 0, 0}, {500, 500, 0}})};
    joinRuns(runs, {});
    CHECK(near(clearOfBends(runs[0], {250, 0, 0}, 45), {250, 0, 0}));
    CHECK(near(clearOfBends(runs[0], {490, 0, 0}, 45), {500 - 76.2f - 45, 0, 0}));
    CHECK(near(clearOfBends(runs[0], {0, 0, 0}, 45), {0, 0, 0}));   // a free end takes a flange
}

// The internal CFD solves inside this mesh, so it must be closed and hold the bore's volume.
static void boreIsClosed() {
    auto r = run("r1", {{0, 0, 0}, {500, 0, 0}, {500, 400, 0}, {500, 400, 300}});
    Soup m; appendRun(m, r, 52.5f, 96);
    std::map<std::array<float, 6>, int> edges;
    double volume = 0;
    for (std::size_t t = 0; t < m.xyz.size(); t += 9) {
        const auto p = [&](int k) { return Point{m.xyz[t + k*3], m.xyz[t + k*3 + 1], m.xyz[t + k*3 + 2]}; };
        volume += dot(p(0), cross(p(1), p(2))) / 6.0;
        for (int k = 0; k < 3; ++k) {
            const Point a = p(k), b = p((k + 1) % 3);
            ++edges[{a.x, a.y, a.z, b.x, b.y, b.z}];
            --edges[{b.x, b.y, b.z, a.x, a.y, a.z}];
        }
    }
    int open = 0;
    for (const auto& e : edges) open += e.second != 0;
    CHECK(open == 0);
    double length = 0;
    for (std::size_t i = 1; i < r.rounded.size(); ++i) length += ::length(r.rounded[i] - r.rounded[i - 1]);
    CHECK(std::fabs(volume / (3.14159265 * 26.25 * 26.25 * length) - 1) < 0.01);
}

int main() {
    boreIsClosed();
    separateRunsMeetAtTheElbow();
    shortLegsShareWhatThereIs();
    straightAndFreeEndsAreUntouched();
    teeAndReducerCutTheirPipes();
    fittingsStayOffBends();
    std::printf(failures ? "test_pipe_geom: %d failure(s)\n" : "test_pipe_geom OK\n", failures);
    return failures ? 1 : 0;
}
