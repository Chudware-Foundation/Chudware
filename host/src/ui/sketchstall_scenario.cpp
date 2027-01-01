// CHUDWARE_SHOT=sketchstall — see sketchstall_scenario.h.
#include "sketchstall_scenario.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../renderer.h"
#include "../ui_theme.h"
#include "anim.h"
#include "camera_anim.h"
#include "property_manager.h"
#include "sim/sim_scene.h"
#include "sketch_mode.h"
#include "viewport_panel.h"

namespace ui {
namespace {

namespace FS = core::framestats;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

enum Step {
    Build, Warmup, EnterLate, PlaceLate, RapidLate, LeaveTool, DragLate, UndoLate, RedoLate, BurstLate,
    ExitLate, EnterBase, DragBase, BurstBase, ExitBase, FormOpen, FormPick, FormPickFast,
    FormHover, FormCancel, Finish
};

constexpr double kPlateHeight = 8.0, kPitch = 10.0;
constexpr int kSlowSegments = 3, kRapidSegments = 4;
constexpr int kDragMoves = 12;

struct Point { double u = 0, v = 0; };

struct Stall {
    bool init = false, want = false, done = false, failed = false;
    bool gate = false;      // wait for the document to settle before the next step acts
    int step = Build;
    int holes = 6;
    double warmupMs = 0;    // idle time between building the part and the first step
    Clock::time_point built{};
    int count = 0;          // progress inside the current step
    int sub = 0;            // gesture stage inside the current step
    int idle = 0;           // consecutive settled frames
    int frames = 0;         // frames spent in the current wait
    int baseRevision = -1;
    int features = 0;       // feature count of the finished part
    double half = 0;        // half the plate side as built
    double unit = 1;        // the plate is 80 units across whatever the grid, so the pointer
                            // gestures cover the same pixels at every size
    bool noted = false;     // the current step's latency is recorded
    double settleMs = 0;
    double routedMs = -1, startedMs = -1;   // form picks: click -> in the form -> preview sent
    std::string dir, baseFid, lateFid, lateLast, baseCorner;
    std::vector<Point> path;         // the polyline the Line tool draws
    Point dragFrom, dragTo, baseFrom, baseTo;
    std::array<std::array<float, 3>, 4> edges{};   // plate top edge midpoints (world)
    ImVec2 pointer{-1, -1};
    const char* phase = "setup";
    const char* tickPhase = "setup";   // the phase the frame being timed started in
    AppState* st = nullptr;
    Json report;
    Clock::time_point started, lastTick, requested;
};
Stall g;

double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

void fail(const std::string& why) {
    g.failed = g.done = true;
    g.report["error"] = std::string(g.phase) + ": " + why;
    if (g.st) {   // what the app said on the way here
        std::lock_guard<std::mutex> lock(g.st->logMtx);
        const size_t n = std::min<size_t>(g.st->logSize, 40);
        for (size_t i = g.st->logSize - n; i < g.st->logSize; ++i)
            g.report["log"].push_back(g.st->log[(g.st->logHead + i) % AppState::kLogCapacity]);
        for (const auto& t : g.st->toasts) g.report["toasts"].push_back(t.msg);
    }
    std::fprintf(stderr, "sketchstall: FAILED %s: %s\n", g.phase, why.c_str());
    FS::setPhase("failed");
}

void enter(const char* phase, int step, bool gate = true) {
    g.phase = phase;   // takes effect on the next frame: this one still belongs to the old phase
    g.step = step;
    g.count = g.sub = g.idle = g.frames = 0;
    g.gate = gate;
    g.noted = false;
    g.requested = Clock::now();
    std::printf("sketchstall: %s\n", phase);
    std::fflush(stdout);
}

void swapFrame(GLFWwindow* win) {
    FS::Scope timing("swap");
    glfwSwapBuffers(win);
    FS::markSwap(timing.elapsedMs());
}

// ---- document readers -----------------------------------------------------------------------

const Json* featureOf(const Json& tree, const std::string& id) {
    const auto it = tree.find("features");
    if (it == tree.end() || !it->is_array()) return nullptr;
    for (const auto& f : *it)
        if (f.is_object() && f.value("id", std::string()) == id) return &f;
    return nullptr;
}

int featureCount(const Json& tree) {
    const auto it = tree.find("features");
    return it != tree.end() && it->is_array() ? static_cast<int>(it->size()) : 0;
}

const Json* entitiesOf(const Json& tree, const std::string& sketch) {
    const Json* f = featureOf(tree, sketch);
    if (!f) return nullptr;
    const auto p = f->find("params");
    if (p == f->end() || !p->is_object()) return nullptr;
    const auto e = p->find("entities");
    return e != p->end() && e->is_array() ? &*e : nullptr;
}

// The drawn (non-construction) lines of a sketch, in creation order.
std::vector<const Json*> linesOf(const Json& tree, const std::string& sketch) {
    std::vector<const Json*> out;
    if (const Json* ents = entitiesOf(tree, sketch))
        for (const auto& e : *ents)
            if (e.is_object() && e.value("type", std::string()) == "line" &&
                !e.value("construction", false))
                out.push_back(&e);
    return out;
}

bool pointOf(const Json& entity, const char* key, Point& out) {
    const auto it = entity.find(key);
    if (it == entity.end() || !it->is_array() || it->size() < 2) return false;
    out.u = (*it)[0].get<double>();
    out.v = (*it)[1].get<double>();
    return true;
}

bool entityPoint(const Json& tree, const std::string& sketch, const std::string& entity,
                 const char* key, Point& out) {
    if (const Json* ents = entitiesOf(tree, sketch))
        for (const auto& e : *ents)
            if (e.is_object() && e.value("id", std::string()) == entity) return pointOf(e, key, out);
    return false;
}

double dist(const Point& a, const Point& b) { return std::hypot(a.u - b.u, a.v - b.v); }

// The engine's own copy of the document, read past the mirror.
bool engineTree(AppState& st, Json& tree) {
    std::string err;
    return st.worker.call("doc_tree", {{"doc_id", st.docMirror.docId()}}, tree, err, 120000) &&
           tree.is_object() && !tree.contains("code");
}

// What the GUI holds for a sketch must be what the engine holds.
bool sameSketch(AppState& st, const std::string& sketch, std::string& why) {
    Json engine;
    if (!engineTree(st, engine)) { why = "doc_tree failed"; return false; }
    const Json* mine = entitiesOf(st.docMirror.tree(), sketch);
    const Json* theirs = entitiesOf(engine.contains("tree") ? engine["tree"] : engine, sketch);
    if (!mine || !theirs) { why = "sketch " + sketch + " is missing"; return false; }
    if (engine.value("revision", -1) != st.docMirror.revision()) {
        why = "mirror revision " + std::to_string(st.docMirror.revision()) + ", engine " +
              std::to_string(engine.value("revision", -1));
        return false;
    }
    if (*mine != *theirs) {
        why = "the GUI's sketch differs from the engine's (" + std::to_string(mine->size()) +
              " vs " + std::to_string(theirs->size()) + " entities)";
        return false;
    }
    return true;
}

// ---- frame bookkeeping ----------------------------------------------------------------------

// No document work is queued or in flight, and the mesh on screen is the active document's
// current revision.
bool settled(const AppState& st) {
    return st.rebuildsInFlight == 0 && !st.rpc.interactionBusy() && st.isActiveMirrorDoc() &&
           st.hasDocMesh && st.committedMeshDocId == st.docMirror.docId() &&
           st.committedMeshRevision == st.docMirror.revision();
}

// Inside a sketch the mesh stays at the revision the session opened on.
bool quiet(const AppState& st) {
    return st.rebuildsInFlight == 0 && !st.rpc.interactionBusy() && st.isActiveMirrorDoc();
}

bool heldFor(bool ok, int frames = 6) {
    if (!ok) {
        g.idle = 0;
        return false;
    }
    if (g.idle++ == 0) g.settleMs = msSince(g.requested);
    return g.idle >= frames;
}

void request() {
    g.requested = Clock::now();
    g.idle = g.frames = 0;
}

bool timedOut(const char* what, double seconds = 240.0) {
    if (msSince(g.requested) < seconds * 1000.0) return false;
    fail(std::string("timed out waiting for ") + what);
    return true;
}

// ---- pointer --------------------------------------------------------------------------------

bool project(AppState& st, double x, double y, double z, ImVec2& screen) {
    if (!st.renderer || !ui::viewportBackdrop().valid()) return false;
    ui::simscene::ViewportCtx vp;
    vp.cam = st.renderer->camera();
    vp.imgMin = ui::viewportBackdrop().screenMin;
    vp.imgMax = ui::viewportBackdrop().screenMax;
    vp.vw = vp.cam.vpWidth;
    vp.vh = vp.cam.vpHeight;
    ImVec2 lo, hi;
    const float world[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
    return vp.vw > 0 && vp.vh > 0 && ui::viewportClearRect(lo, hi) &&
           ui::simscene::worldToScreen(vp, world, screen) && screen.x > lo.x + 8 &&
           screen.x < hi.x - 8 && screen.y > lo.y + 8 && screen.y < hi.y - 8;
}

void moveTo(const ImVec2& p) {
    g.pointer = p;
    ImGui::GetIO().AddMousePosEvent(p.x, p.y);
}

// A click at `p` over three frames: move, press, release. True on the release frame.
bool click(const ImVec2& p) {
    ImGuiIO& io = ImGui::GetIO();
    moveTo(g.sub == 0 ? p : g.pointer);
    if (g.sub == 1) io.AddMouseButtonEvent(0, true);
    if (g.sub == 2) io.AddMouseButtonEvent(0, false);
    if (++g.sub < 3) return false;
    g.sub = 0;
    return true;
}

// Ctrl+<key> over two frames. True on release.
bool pressCtrl(ImGuiKey key) {
    ImGuiIO& io = ImGui::GetIO();
    if (g.sub == 0) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(key, true);
        g.sub = 1;
        return false;
    }
    io.AddKeyEvent(key, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    g.sub = 0;
    return true;
}

// Press at `from` (sketch coordinates at height z), move to `to` over kDragMoves frames, hold
// until the transient solves have drained, then release. True once released.
bool drag(AppState& st, const Point& from, const Point& to, double z) {
    ImGuiIO& io = ImGui::GetIO();
    const int k = g.sub;
    const double t = std::clamp(static_cast<double>(k - 1) / kDragMoves, 0.0, 1.0);
    ImVec2 screen;
    if (!project(st, from.u + (to.u - from.u) * t, from.v + (to.v - from.v) * t, z, screen)) {
        fail("the drag left the viewport");
        return false;
    }
    moveTo(screen);
    if (k == 1) io.AddMouseButtonEvent(0, true);
    if (k == kDragMoves + 4) {
        if (st.rpc.interactionBusy()) return false;   // the last sample has to land first
        io.AddMouseButtonEvent(0, false);
    }
    if (++g.sub < kDragMoves + 6) return false;
    g.sub = 0;
    return true;
}

// ---- setup ----------------------------------------------------------------------------------

Json dim(double value) { return Json{{"value", value}, {"expr", nullptr}}; }

bool apply(AppState& st, const Json& op, core::OpsResponse& r, bool load = false) {
    r = st.docMirror.applyOps(st.worker, Json::array({op}));
    std::string err;
    if (!r.ok || (load && (r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)))) {
        fail("setup: " + r.error_message + (err.empty() ? "" : " " + err));
        return false;
    }
    return true;
}

std::string newId(const core::OpsResponse& r) {
    return r.id_map.is_object() && r.id_map.contains("$0") ? r.id_map["$0"].get<std::string>()
                                                          : std::string();
}

bool build(AppState& st) {
    std::string err;
    if (!st.docMirror.newPart(st.worker, err)) { fail("new part: " + err); return false; }
    st.clearViewportForNewDoc();
    st.addDocTab(/*isAssembly=*/false);
    g.unit = g.holes * 0.5;
    const double h = g.half = 40.0 * g.unit;
    core::OpsResponse r;
    const auto sketch = [&](const char* name, double offset, bool load) {
        Json params = {{"entities", Json::array()}, {"constraints", Json::array()}};
        if (offset != 0.0) params["offset"] = dim(offset);
        return apply(st, {{"op", "add_feature"}, {"feature", {
            {"type", "sketch"}, {"name", name}, {"refs", {{"plane", "plane.top"}}},
            {"params", params}}}}, r, load) ? newId(r) : std::string();
    };
    g.baseFid = sketch("Plate profile", 0.0, false);
    if (g.baseFid.empty()) return false;
    // A closed rectangle, one corner fixed and no dimensions: the opposite corner drags freely.
    const double corners[4][2] = {{-h, -h}, {h, -h}, {h, h}, {-h, h}};
    std::string ids[4];
    for (int i = 0; i < 4; ++i) {
        Json cs = Json::array({{{"type", i % 2 ? "vertical" : "horizontal"}, {"refs", {"$self"}}}});
        if (i > 0) cs.push_back({{"type", "coincident"}, {"refs", {ids[i - 1] + ".p2", "$self.p1"}}});
        const auto& a = corners[i];
        const auto& b = corners[(i + 1) % 4];
        if (!apply(st, {{"op", "sketch_add_entity"}, {"sketch", g.baseFid},
                        {"entity", {{"type", "line"}, {"p1", {a[0], a[1]}}, {"p2", {b[0], b[1]}}}},
                        {"constraints", cs}}, r))
            return false;
        ids[i] = newId(r);
    }
    for (const Json& c : {Json{{"type", "coincident"}, {"refs", {ids[3] + ".p2", ids[0] + ".p1"}}},
                          Json{{"type", "fix"}, {"refs", {ids[0] + ".p1"}}}})
        if (!apply(st, {{"op", "sketch_add_constraint"}, {"sketch", g.baseFid}, {"constraint", c}}, r))
            return false;
    g.baseCorner = ids[1];   // its p2 is the corner opposite the fixed one
    if (!apply(st, {{"op", "add_feature"}, {"feature", {
            {"type", "extrude"}, {"name", "Plate"},
            {"params", {{"depth", dim(kPlateHeight)}, {"end", "blind"}, {"mode", "boss"}}},
            {"refs", {{"profile", Json::array({{{"kind", "region"}, {"sketch", g.baseFid},
                                               {"centroid", {0.0, 0.0}}, {"hint_index", 0}}})}}}}}},
               r))
        return false;
    Json positions = Json::array();
    for (int y = 0; y < g.holes; ++y)
        for (int x = 0; x < g.holes; ++x)
            positions.push_back({(x - (g.holes - 1) * 0.5) * kPitch, (y - (g.holes - 1) * 0.5) * kPitch});
    if (!apply(st, {{"op", "add_feature"}, {"feature", {
            {"type", "hole"}, {"name", "Hole grid"}, {"params", {
                {"style", "simple"}, {"standard", "custom"}, {"diameter", dim(5)},
                {"end", "through_all"}, {"positions", positions}}},
            {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}}, r))
        return false;
    g.lateFid = sketch("Detail", kPlateHeight, /*load=*/true);
    if (g.lateFid.empty()) return false;
    for (const auto& s : r.feature_status)
        if (s.is_object() && !s.value("ok", true)) {
            fail("setup: feature " + s.value("id", std::string("?")) + " did not build: " +
                 s.value("message", std::string()));
            return false;
        }
    g.features = featureCount(st.docMirror.tree());
    // A zigzag in the plate's solid margin, clear of the holes and of the outer edges. No two
    // points share a coordinate and no two segments a direction, so nothing is inferred.
    const double rise[] = {-11.0, 8.0, -5.0, 11.0, -8.0, 2.0, -2.0, 5.0};
    for (int i = 0; i <= kSlowSegments + kRapidSegments; ++i)
        g.path.push_back({(-28.0 + 8.0 * i) * g.unit, (24.0 + rise[i]) * g.unit});
    // The measured paths are the edit round trips; keep the automatic relations out of them.
    st.settings.sketchDragSnapRelations = false;
    st.sketchMode->applyPreferences(st.settings.sketchShowGrid, /*autoAlignRelations=*/false);
    return true;
}

// The rebuilt part has every feature built and none left rolled back.
bool historyComplete(AppState& st, std::string& why) {
    if (featureCount(st.docMirror.tree()) != g.features) {
        why = std::to_string(featureCount(st.docMirror.tree())) + " features, expected " +
              std::to_string(g.features);
        return false;
    }
    for (const auto& s : st.docMirror.featureStatus())
        if (s.is_object() && (s.value("rolled_back", false) || !s.value("ok", true))) {
            why = "feature " + s.value("id", std::string("?")) + " is " +
                  (s.value("rolled_back", false) ? "rolled back" : "failed");
            return false;
        }
    return true;
}

int wellEdges(AppState& st) {
    return st.propertyManager ? static_cast<int>(st.propertyManager->activeWellEdgeRows().size()) : 0;
}

}  // namespace

void sketchStallTick(AppState& st) {
    if (!g.init) {
        g.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        g.want = st.shot && mode && std::strcmp(mode, "sketchstall") == 0;
        if (!g.want) return;
        if (const char* v = std::getenv("CHUDWARE_SKETCHSTALL_HOLES")) g.holes = std::max(2, std::atoi(v));
        if (const char* v = std::getenv("CHUDWARE_SKETCHSTALL_WARMUP_MS")) g.warmupMs = std::atof(v);
        const char* out = std::getenv("CHUDWARE_SKETCHSTALL_OUT");
        const char* repo = std::getenv("CHUDWARE_REPO");
        g.dir = out && *out ? std::string(out) : std::string(repo ? repo : ".") + "/scratch/sketchstall";
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(g.dir), ec);
        g.report = {{"scenario", "sketchstall"}, {"ok", false}, {"holes", g.holes * g.holes},
                    {"phases", Json::object()}, {"steps", Json::object()}};
        g.started = Clock::now();
        FS::setPhase("setup");
        st.showFeatureTree = true;
        st.activeWorkspace = AppState::Workspace::Model;
        st.shotWorkspacePin = static_cast<int>(AppState::Workspace::Model);
        if (ec) fail("cannot create " + g.dir + ": " + ec.message());
    }
    if (!g.want || g.done) return;
    g.st = &st;
    ui::anim::requestFrames();

    // Presented-frame intervals per phase: what a user would have seen as a hitch.
    const auto now = Clock::now();
    if (g.lastTick != Clock::time_point{}) {
        auto& p = g.report["phases"][g.tickPhase];
        if (!p.is_object())
            p = {{"frames", 0}, {"max_frame_ms", 0.0}, {"over_33ms", 0}, {"over_100ms", 0}};
        const double ms = std::chrono::duration<double, std::milli>(now - g.lastTick).count();
        p["frames"] = p["frames"].get<int>() + 1;
        p["max_frame_ms"] = std::max(p["max_frame_ms"].get<double>(), ms);
        if (ms > 33.0) p["over_33ms"] = p["over_33ms"].get<int>() + 1;
        if (ms > 100.0) p["over_100ms"] = p["over_100ms"].get<int>() + 1;
    }
    g.lastTick = now;
    g.tickPhase = g.phase;
    FS::setPhase(g.phase);

    if (msSince(g.started) > 1800000.0) {
        fail("timed out");
        return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    // Headless backends report an absent mouse between injected gestures.
    if (g.pointer.x >= 0) ImGui::GetIO().AddMousePosEvent(g.pointer.x, g.pointer.y);
    auto* sk = st.sketchMode;
    auto* pm = st.propertyManager;
    if (!sk || !pm) { fail("no sketch editor or property manager"); return; }
    if (g.gate) {
        const bool ok = sk->active() ? quiet(st) : settled(st);
        if (!heldFor(ok && !ui::cameraAnimating(), 10)) return;
        g.gate = false;
        g.idle = 0;
    }
    const Json& tree = st.docMirror.tree();
    auto& steps = g.report["steps"];
    std::string why;

    switch (g.step) {
    case Build:
        if (!build(st)) return;
        g.built = Clock::now();
        g.step = Warmup;
        return;

    case Warmup:
        // Application startup is still loading things for a few seconds after the first frame.
        if (msSince(g.built) < g.warmupMs) return;
        enter("sk_enter", EnterLate);
        return;

    case EnterLate:
        if (g.count == 0) {
            request();
            if (!sk->enterForFeature(st, g.lateFid)) { fail("the late sketch did not open"); return; }
            steps["sk_enter_ms"] = msSince(g.requested);
            g.count = 1;
            return;
        }
        if (!heldFor(quiet(st) && !ui::cameraAnimating(), 20)) { timedOut("the sketch view"); return; }
        if (!sk->onRibbonCommand(st, "sk_line")) { fail("the Line tool did not arm"); return; }
        enter("sk_place", PlaceLate, /*gate=*/false);
        return;

    case PlaceLate: {
        // One click per point (g.count of them so far); from the second on, each click commits
        // a segment, which is waited out before the next click.
        if (g.sub == 0) {
            const int expect = std::max(0, g.count - 1);
            const int lines = static_cast<int>(linesOf(tree, g.lateFid).size());
            if (lines < expect || !quiet(st)) { timedOut("a placed segment"); return; }
            if (lines != expect) {
                fail(std::to_string(g.count) + " clicks left " + std::to_string(lines) + " lines");
                return;
            }
            if (expect > 0 && !g.noted) steps["sk_place_ms"].push_back(msSince(g.requested));
            g.noted = true;
            if (expect == kSlowSegments) {
                enter("sk_rapid", RapidLate, /*gate=*/false);
                return;
            }
        }
        ImVec2 screen;
        if (!project(st, g.path[g.count].u, g.path[g.count].v, kPlateHeight, screen)) {
            fail("a sketch point is outside the viewport");
            return;
        }
        if (g.sub == 1) {
            request();
            g.noted = false;
        }
        if (click(screen)) ++g.count;
        return;
    }

    case RapidLate: {
        // The remaining points back to back: each click lands while the previous segment's
        // engine work may still be running.
        const int total = kSlowSegments + kRapidSegments;
        if (g.count < kRapidSegments) {
            ImVec2 screen;
            const Point& p = g.path[kSlowSegments + 1 + g.count];
            if (!project(st, p.u, p.v, kPlateHeight, screen)) {
                fail("a sketch point is outside the viewport");
                return;
            }
            if (g.count == 0 && g.sub == 1) request();
            if (click(screen)) ++g.count;
            return;
        }
        if (static_cast<int>(linesOf(tree, g.lateFid).size()) < total || !heldFor(quiet(st))) {
            timedOut("the rapid segments");
            return;
        }
        const auto lines = linesOf(tree, g.lateFid);
        if (static_cast<int>(lines.size()) != total) {
            fail("the rapid clicks left " + std::to_string(lines.size()) + " lines, expected " +
                 std::to_string(total));
            return;
        }
        // In order, each segment starting where the previous one ended.
        for (int i = 0; i < total; ++i) {
            Point a, b;
            if (!pointOf(*lines[i], "p1", a) || !pointOf(*lines[i], "p2", b) ||
                dist(a, g.path[i]) > g.unit || dist(b, g.path[i + 1]) > g.unit) {
                fail("segment " + std::to_string(i + 1) + " is not where it was clicked");
                return;
            }
        }
        steps["sk_rapid_ms"] = g.settleMs;
        g.lateLast = lines.back()->value("id", std::string());
        pointOf(*lines.back(), "p2", g.dragFrom);
        g.dragTo = {g.dragFrom.u + 6.0 * g.unit, g.dragFrom.v - 5.0 * g.unit};
        g.step = LeaveTool;
        g.count = g.sub = 0;
        return;
    }

    case LeaveTool: {
        // Escape drops the chain, a second one the tool.
        if (std::string(sk->activeToolCmd()).empty() && g.sub == 0) {
            enter("sk_drag", DragLate, /*gate=*/true);
            return;
        }
        ImGuiIO& io = ImGui::GetIO();
        if (g.sub == 0) io.AddKeyEvent(ImGuiKey_Escape, true);
        if (g.sub == 1) io.AddKeyEvent(ImGuiKey_Escape, false);
        if (++g.sub >= 4) {
            g.sub = 0;
            if (++g.count > 6) fail("Escape did not leave the Line tool");
        }
        return;
    }

    case DragLate: {
        if (g.count == 0) {
            if (g.sub == 0) {
                g.baseRevision = st.docMirror.revision();
                request();
            }
            if (drag(st, g.dragFrom, g.dragTo, kPlateHeight)) g.count = 1;
            return;
        }
        Point p;
        const bool moved = entityPoint(tree, g.lateFid, g.lateLast, "p2", p) &&
                           dist(p, g.dragFrom) > g.unit;
        if (!moved || !heldFor(quiet(st))) {
            if (timedOut("the drag to commit", 30.0))
                g.report["error"] = g.report["error"].get<std::string>() + " (point at " +
                    std::to_string(p.u) + ", " + std::to_string(p.v) + ", pressed at " +
                    std::to_string(g.dragFrom.u) + ", " + std::to_string(g.dragFrom.v) + ", revision " +
                    std::to_string(st.docMirror.revision()) + ")";
            return;
        }
        if (dist(p, g.dragTo) > g.unit) {
            fail("the dragged point ended at (" + std::to_string(p.u) + ", " + std::to_string(p.v) + ")");
            return;
        }
        if (st.docMirror.revision() != g.baseRevision + 1) {
            fail("one drag moved the revision from " + std::to_string(g.baseRevision) + " to " +
                 std::to_string(st.docMirror.revision()));
            return;
        }
        steps["sk_drag_commit_ms"] = g.settleMs;
        g.dragTo = p;
        enter("sk_undo", UndoLate, /*gate=*/true);
        return;
    }

    case UndoLate:
    case RedoLate: {
        const bool redo = g.step == RedoLate;
        if (g.count == 0) {
            if (g.sub == 0) {
                g.baseRevision = st.docMirror.revision();
                request();
            }
            if (pressCtrl(redo ? ImGuiKey_Y : ImGuiKey_Z)) g.count = 1;
            return;
        }
        if (st.docMirror.revision() == g.baseRevision || sk->sessionBusy() ||
            !heldFor(quiet(st))) {
            timedOut(redo ? "redo" : "undo");
            return;
        }
        Point p;
        if (!sk->active() || !entityPoint(tree, g.lateFid, g.lateLast, "p2", p) ||
            dist(p, redo ? g.dragTo : g.dragFrom) > 0.01) {
            fail(std::string(redo ? "redo" : "undo") + " did not restore the dragged point");
            return;
        }
        steps[redo ? "sk_redo_ms" : "sk_undo_ms"] = g.settleMs;
        if (redo) enter("sk_burst", BurstLate, /*gate=*/true);
        else { g.step = RedoLate; g.count = g.sub = 0; }
        return;
    }

    case BurstLate: {
        // Two undos and two redos pressed back to back: the drag and the last line go and come
        // back, in the order pressed.
        static constexpr ImGuiKey keys[] = {ImGuiKey_Z, ImGuiKey_Z, ImGuiKey_Y, ImGuiKey_Y};
        if (g.count < 4) {
            if (g.count == 0 && g.sub == 0) request();
            if (pressCtrl(keys[g.count])) ++g.count;
            return;
        }
        if (sk->sessionBusy() || !heldFor(quiet(st))) { timedOut("the undo burst"); return; }
        Point p;
        if (!sk->active() || !entityPoint(tree, g.lateFid, g.lateLast, "p2", p) ||
            dist(p, g.dragTo) > 0.01 ||
            static_cast<int>(linesOf(tree, g.lateFid).size()) != kSlowSegments + kRapidSegments) {
            fail("two undos and two redos did not return the sketch to where it was");
            return;
        }
        steps["sk_burst_ms"] = g.settleMs;
        enter("sk_exit", ExitLate, /*gate=*/true);
        return;
    }

    case ExitLate:
    case ExitBase: {
        const bool base = g.step == ExitBase;
        if (g.count == 0) {
            request();
            sk->onRibbonCommand(st, "sketch_exit");
            steps[base ? "base_exit_call_ms" : "sk_exit_call_ms"] = msSince(g.requested);
            g.count = 1;
            return;
        }
        if (sk->active() || !heldFor(settled(st) && !ui::cameraAnimating())) {
            timedOut("the sketch to close");
            return;
        }
        if (!historyComplete(st, why) || !sameSketch(st, base ? g.baseFid : g.lateFid, why)) {
            fail(why);
            return;
        }
        steps[base ? "base_exit_ms" : "sk_exit_ms"] = g.settleMs;
        if (!base) {
            const int lines = static_cast<int>(linesOf(tree, g.lateFid).size());
            if (lines != kSlowSegments + kRapidSegments) {
                fail("the finished sketch has " + std::to_string(lines) + " lines");
                return;
            }
            enter("base_enter", EnterBase);
            return;
        }
        Point corner;
        if (!entityPoint(tree, g.baseFid, g.baseCorner, "p2", corner) || dist(corner, g.baseTo) > g.unit) {
            fail("the plate corner is not where it was dragged");
            return;
        }
        // Midpoints of the plate's four top edges, from the profile as it is now.
        const float lo = static_cast<float>(-g.half), hx = static_cast<float>(corner.u),
                    hy = static_cast<float>(corner.v), z = static_cast<float>(kPlateHeight);
        g.edges = {{{(lo + hx) * 0.5f, lo, z}, {hx, (lo + hy) * 0.5f, z},
                    {(lo + hx) * 0.5f, hy, z}, {lo, (lo + hy) * 0.5f, z}}};
        enter("pm_open", FormOpen);
        return;
    }

    case EnterBase:
        if (g.count == 0) {
            request();
            if (!sk->enterForFeature(st, g.baseFid)) { fail("the profile sketch did not open"); return; }
            steps["base_enter_ms"] = msSince(g.requested);
            g.count = 1;
            return;
        }
        if (!heldFor(quiet(st) && !ui::cameraAnimating(), 20)) { timedOut("the sketch view"); return; }
        if (!entityPoint(tree, g.baseFid, g.baseCorner, "p2", g.baseFrom)) {
            fail("the profile corner is missing");
            return;
        }
        g.baseTo = {g.baseFrom.u + 2.0 * g.unit, g.baseFrom.v + 1.5 * g.unit};
        enter("base_drag", DragBase, /*gate=*/false);
        return;

    case DragBase: {
        if (g.count == 0) {
            if (g.sub == 0) request();
            if (drag(st, g.baseFrom, g.baseTo, 0.0)) g.count = 1;
            return;
        }
        Point p;
        const bool moved = entityPoint(tree, g.baseFid, g.baseCorner, "p2", p) &&
                           dist(p, g.baseFrom) > g.unit;
        if (!moved || !heldFor(quiet(st))) { timedOut("the profile drag to commit"); return; }
        steps["base_drag_commit_ms"] = g.settleMs;
        g.baseTo = p;
        enter("base_undo", BurstBase, /*gate=*/true);
        return;
    }

    case BurstBase: {
        // Undo and redo the drag, then Finish without waiting for either: the finish has to
        // close the sketch as the redo left it.
        static constexpr ImGuiKey keys[] = {ImGuiKey_Z, ImGuiKey_Y};
        if (g.count < 2) {
            if (pressCtrl(keys[g.count])) ++g.count;
            return;
        }
        enter("base_exit", ExitBase, /*gate=*/false);
        return;
    }

    case FormOpen:
        if (g.count == 0) {
            request();
            if (!pm->openForCommand(st, "fillet")) { fail("the Fillet form did not open"); return; }
            steps["pm_open_ms"] = msSince(g.requested);
            g.count = 1;
            return;
        }
        if (!heldFor(settled(st), 20)) { timedOut("the Fillet form"); return; }
        if (!st.renderer->reusedFrame()) { fail("an idle form redraws the 3D view every frame"); return; }
        enter("pm_pick", FormPick, /*gate=*/false);
        return;

    case FormPick: {
        // Two edges, each waited out until its preview is on screen.
        if (g.sub == 0 && g.count > 0) {
            // When the click reached the form, and when the engine started on its preview.
            if (g.routedMs < 0 && wellEdges(st) >= g.count) g.routedMs = msSince(g.requested);
            if (g.startedMs < 0 && st.rebuildsInFlight > 0) g.startedMs = msSince(g.requested);
            if (wellEdges(st) < g.count || pm->previewPending() || !heldFor(settled(st))) {
                timedOut("a fillet preview");
                return;
            }
            steps["pm_pick_ms"].push_back(g.settleMs);
            steps["pm_pick_routed_ms"].push_back(g.routedMs);
            steps["pm_pick_preview_started_ms"].push_back(g.startedMs);
        }
        if (g.count >= 2) {
            if (wellEdges(st) != 2) {
                fail("two edge clicks left " + std::to_string(wellEdges(st)) + " edges in the form");
                return;
            }
            enter("pm_pick_fast", FormPickFast, /*gate=*/false);
            return;
        }
        ImVec2 screen;
        const auto& e = g.edges[g.count];
        if (!project(st, e[0], e[1], e[2], screen)) { fail("a plate edge is outside the viewport"); return; }
        if (g.sub == 1) {
            request();
            g.routedMs = g.startedMs = -1;
        }
        if (click(screen)) ++g.count;
        return;
    }

    case FormPickFast: {
        // Two more, the second while the first one's preview is still being built.
        if (g.count < 2) {
            if (g.count == 1 && g.sub == 0) {
                const bool building = st.rebuildsInFlight > 0;
                if (!building && msSince(g.requested) < 3000.0) return;
                steps["pm_pick_fast_during_preview"] = building;
            }
            ImVec2 screen;
            const auto& e = g.edges[2 + g.count];
            if (!project(st, e[0], e[1], e[2], screen)) { fail("a plate edge is outside the viewport"); return; }
            if (g.count == 0 && g.sub == 1) request();
            if (click(screen)) ++g.count;
            return;
        }
        if (pm->previewPending() || !heldFor(settled(st), 30)) { timedOut("the fast picks"); return; }
        steps["pm_pick_fast_ms"] = g.settleMs;
        steps["pm_pick_fast_edges"] = wellEdges(st) - 2;   // 2 when neither click was lost
        enter("pm_hover", FormHover, /*gate=*/false);
        return;
    }

    case FormHover: {
        // A radius change rebuilds the preview; sweep the pointer over the plate meanwhile.
        if (g.count == 0) {
            request();
            if (!pm->dragSetDim("radius", 2.6)) { fail("the Fillet radius did not take a value"); return; }
            g.count = 1;
        }
        if (g.frames < 150) {
            const double t = g.frames / 150.0;
            ImVec2 screen;
            if (project(st, (t - 0.5) * 1.6 * g.half, std::sin(t * 12.0) * 0.6 * g.half, kPlateHeight, screen))
                moveTo(screen);
            ++g.frames;
            return;
        }
        if (pm->previewPending() || !heldFor(settled(st))) { timedOut("the radius preview"); return; }
        steps["pm_radius_preview_ms"] = g.settleMs;
        enter("pm_cancel", FormCancel, /*gate=*/false);
        return;
    }

    case FormCancel:
        if (g.count == 0) {
            request();
            pm->cancelEditsAsync(st);   // what the form's Cancel button calls
            steps["pm_cancel_call_ms"] = msSince(g.requested);
            g.count = 1;
            return;
        }
        if (pm->active() || !heldFor(settled(st))) { timedOut("the form to close"); return; }
        if (!historyComplete(st, why)) { fail("after Cancel: " + why); return; }
        if (tree.contains("features") && tree["features"].is_array())
            for (const Json& f : tree["features"])
                if (f.is_object() && f.value("type", std::string()) == "fillet") {
                    fail("Cancel left the previewed fillet in the part");
                    return;
                }
        steps["pm_cancel_ms"] = g.settleMs;
        g.step = Finish;
        return;

    default:
        FS::setPhase("final");
        g.done = true;
        return;
    }
}

bool sketchStallEndFrame(AppState& st, bool& breakLoop) {
    if (!g.want) return false;
    ++st.frame;
    swapFrame(st.win);
    if (g.done) {
        g.report["ok"] = !g.failed;
        g.report["seconds"] = msSince(g.started) / 1000.0;
        std::ofstream out(std::filesystem::u8path(g.dir + "/report.json"), std::ios::trunc);
        out << g.report.dump(2) << '\n';
        out.close();
        std::printf("sketchstall: report -> %s/report.json ok=%d\n", g.dir.c_str(), (int)!g.failed);
        std::fflush(stdout);
        if (g.failed || !out) {
            FS::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

}  // namespace ui
