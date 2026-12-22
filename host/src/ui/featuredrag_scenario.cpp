// CHUDWARE_SHOT=featuredrag — see featuredrag_scenario.h.
#include "featuredrag_scenario.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "stb_image_write.h"

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../renderer.h"
#include "../ui_theme.h"
#include "anim.h"
#include "camera_anim.h"
#include "property_manager.h"
#include "scenarios_internal.h"
#include "sim/sim_scene.h"
#include "viewport_panel.h"

namespace ui {
namespace {

namespace FS = core::framestats;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

enum Step { Build, Warmup, OpenCreate, DragCreate, AcceptCreate, OpenEdit, DragEdit, AcceptEdit, Finish };

constexpr double kPlateHeight = 8.0, kPitch = 10.0, kBossHeight = 10.0;
constexpr int kMoveFrames = 180;

// The features whose depth is dragged with Edit Feature, one after the other.
struct EditCase {
    const char* name;
    double x, y, sketchZ;     // middle of the profile
    double depth;             // at the press; the document holds 1 mm less
    double side, gain;        // way the dragged face grows along Z, and how far per mm of depth
    std::string fid;
};

struct Drag {
    int moving = 0, changes = 0, stale = 0, longestStale = 0, paneFrames = 0;
    double lastShown = -1e9, lastTarget = -1e9, viewShift = 0;
    std::vector<double> errors, frameMs;
    ImVec2 anchor{-1, -1};
};

struct State {
    bool init = false, want = false, done = false, failed = false, pixels = true;
    int step = Build, holes = 6, sub = 0, idle = 0, previews = 0, lastRevision = -1;
    double half = 0;
    std::string dir, bossSketch, bossFid;
    EditCase edits[3] = {{"edit", 0, 0, 0.0, kPlateHeight + 1.0, 1, 1, {}},
                         {"cut", 0, -25, kPlateHeight, 2.5, -1, 1, {}},
                         {"mid_plane", 0, 25, kPlateHeight, 10.0, 1, 0.5, {}}};
    size_t editing = 0;
    const char* phase = "setup";
    ImVec2 pointer{-1, -1}, press{-1, -1}, axis{0, 0};   // axis: screen px per mm of height
    EditCase face;            // the one being dragged; baseTop is its height at the press
    double baseTop = 0;
    double depth0 = 0, depth = 0;
    bool dragging = false;    // this frame is one of a moving drag
    Drag d;
    std::vector<unsigned char> pane, prevPane;
    int paneW = 0, paneH = 0, savedPane = 0;
    int skipPane = 0;         // frames after a screenshot, which stalls the app long enough to settle
    std::string shoot;
    Json report;
    Clock::time_point started, requested, lastTick;
};
State g;

double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

// A measurement out of bounds is noted and the run goes on, so the report is complete.
void expect(bool ok, const std::string& why) {
    if (ok) return;
    g.failed = true;
    g.report["errors"].push_back(std::string(g.phase) + ": " + why);
    std::fprintf(stderr, "featuredrag: FAILED %s: %s\n", g.phase, why.c_str());
}

void fail(const std::string& why) {
    expect(false, why);
    g.done = true;
}

void enter(const char* phase, int step) {
    g.phase = phase;
    g.step = step;
    g.sub = g.idle = 0;
    g.requested = Clock::now();
    FS::setPhase(phase);
    std::printf("featuredrag: %s\n", phase);
    std::fflush(stdout);
}

void waiting(const char* what) {
    if (msSince(g.requested) > 60000.0) fail(std::string("timed out waiting for ") + what);
}

bool settled(const AppState& st, int frames = 10) {
    const bool ok = st.rebuildsInFlight == 0 && !st.rpc.interactionBusy() && st.hasDocMesh &&
                    st.committedMeshRevision == st.docMirror.revision() && !ui::cameraAnimating();
    g.idle = ok ? g.idle + 1 : 0;
    return g.idle >= frames;
}

bool project(AppState& st, double x, double y, double z, ImVec2& screen) {
    if (!st.renderer || !ui::viewportBackdrop().valid()) return false;
    ui::simscene::ViewportCtx vp;
    vp.cam = st.renderer->camera();
    vp.imgMin = ui::viewportBackdrop().screenMin;
    vp.imgMax = ui::viewportBackdrop().screenMax;
    vp.vw = vp.cam.vpWidth;
    vp.vh = vp.cam.vpHeight;
    const float world[3] = {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
    return vp.vw > 0 && vp.vh > 0 && ui::simscene::worldToScreen(vp, world, screen);
}

// Height of the dragged face as it is drawn this frame: the flat face of the feature that is
// farthest from its sketch on the side it grows to.
double shownFace(const AppState& st, const std::string& fid, double sketchZ, double side) {
    double reach = -1e9;
    const auto& owners = st.docMirror.ownerMap();
    if (const auto owned = owners.find(fid); owned != owners.end())
        for (const auto& bf : owned->second.faces) {
            const auto it = st.faceBBoxCache.find((uint64_t(bf.first) << 32) | bf.second);
            if (it == st.faceBBoxCache.end() || it->second[5] - it->second[2] > 1e-3f) continue;
            reach = std::max(reach, side * (it->second[2] - sketchZ));
        }
    return sketchZ + side * reach + st.renderer->faceDragOffset().z;   // built + not built yet
}

// ---- setup ----------------------------------------------------------------------------------

Json dim(double value) { return Json{{"value", value}, {"expr", nullptr}}; }

std::string apply(AppState& st, const Json& op, bool load = false) {
    const auto r = st.docMirror.applyOps(st.worker, Json::array({op}));
    std::string err;
    if (!r.ok || (load && (r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)))) {
        fail("setup: " + r.error_message + " " + err);
        return {};
    }
    return r.id_map.is_object() && r.id_map.contains("$0") ? r.id_map["$0"].get<std::string>() : "?";
}

std::string square(AppState& st, const char* name, double half, double offset, bool load,
                   double x = 0, double y = 0) {
    const double c[4][2] = {{-half, -half}, {half, -half}, {half, half}, {-half, half}};
    Json lines = Json::array();
    for (int i = 0; i < 4; ++i)
        lines.push_back({{"id", "e" + std::to_string(i + 1)}, {"type", "line"},
                         {"p1", {x + c[i][0], y + c[i][1]}},
                         {"p2", {x + c[(i + 1) % 4][0], y + c[(i + 1) % 4][1]}}});
    Json params = {{"entities", lines}, {"constraints", Json::array()}};
    if (offset != 0.0) params["offset"] = dim(offset);
    return apply(st, {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", name},
                 {"refs", {{"plane", "plane.top"}}}, {"params", params}}}}, load);
}

Json region(const std::string& sketch, double x = 0, double y = 0) {
    return {{"kind", "region"}, {"sketch", sketch}, {"centroid", {x, y}}, {"hint_index", 0}};
}

std::string extrude(AppState& st, const char* name, const std::string& sketch, const EditCase& at,
                    double depth, const char* mode, const char* end) {
    return apply(st, {{"op", "add_feature"}, {"feature", {
        {"type", "extrude"}, {"name", name},
        {"params", {{"depth", dim(depth)}, {"end", end}, {"mode", mode}}},
        {"refs", {{"profile", Json::array({region(sketch, at.x, at.y)})}}}}}});
}

bool build(AppState& st) {
    std::string err;
    if (!st.docMirror.newPart(st.worker, err)) { fail("new part: " + err); return false; }
    st.clearViewportForNewDoc();
    st.addDocTab(/*isAssembly=*/false);
    g.half = (g.holes * 0.5 + 0.5) * kPitch;
    const std::string plateSketch = square(st, "Plate profile", g.half, 0.0, false);
    if (plateSketch.empty()) return false;
    EditCase& plate = g.edits[0];
    plate.fid = extrude(st, "Plate", plateSketch, plate, plate.depth - 1.0, "boss", "blind");
    if (plate.fid.empty()) return false;
    Json positions = Json::array();
    for (int y = 0; y < g.holes; ++y)
        for (int x = 0; x < g.holes; ++x)
            positions.push_back({(x - (g.holes - 1) * 0.5) * kPitch, (y - (g.holes - 1) * 0.5) * kPitch});
    if (apply(st, {{"op", "add_feature"}, {"feature", {
            {"type", "hole"}, {"name", "Hole grid"}, {"params", {
                {"style", "simple"}, {"standard", "custom"}, {"diameter", dim(5)},
                {"end", "through_all"}, {"positions", positions}}},
            {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}}).empty())
        return false;
    for (EditCase* c : {&g.edits[1], &g.edits[2]}) {
        const bool cut = c == &g.edits[1];
        const std::string sketch = square(st, cut ? "Pocket profile" : "Pad profile", 7.0, c->sketchZ,
                                          false, c->x, c->y);
        if (sketch.empty()) return false;
        c->fid = extrude(st, cut ? "Pocket" : "Pad", sketch, *c, c->depth - 1.0, cut ? "cut" : "boss",
                         cut ? "blind" : "mid_plane");
        if (c->fid.empty()) return false;
    }
    g.bossSketch = square(st, "Boss profile", g.half * 0.4, kPlateHeight, true);
    return !g.bossSketch.empty();
}

double depthOf(AppState& st, const std::string& id) {
    const Json& tree = st.docMirror.tree();
    if (const auto it = tree.find("features"); it != tree.end())
        for (const auto& f : *it)
            if (f.value("id", std::string()) == id) {
                const auto& d = f.at("params").at("depth");
                return d.is_object() ? d.value("value", -1.0) : d.get<double>();
            }
    return -1.0;
}

// ---- the drag -------------------------------------------------------------------------------

// Height above the start at frame k: up fast, back down past the start, and to rest.
double pathAt(int k) {
    const double t = std::clamp(k / static_cast<double>(kMoveFrames), 0.0, 1.0);
    return g.depth0 * 1.6 * std::sin(t * 4.0) * (1.0 - 0.45 * t);
}

// Press the depth arrow at the middle of the feature's dragged face, follow
// pathAt, hold, release. True once released.
bool dragArrow(AppState& st, const EditCase& face) {
    ImGuiIO& io = ImGui::GetIO();
    const int k = g.sub++;
    if (k == 0) {
        ImVec2 a, b;
        const double top = face.sketchZ + face.side * face.gain * face.depth;
        if (!project(st, face.x, face.y, top, a) || !project(st, face.x, face.y, top + face.side, b)) {
            fail("the arrow is outside the viewport");
            return false;
        }
        g.axis = ImVec2(b.x - a.x, b.y - a.y);
        const float up = 20.0f * ui::uiScale / std::hypot(g.axis.x, g.axis.y);   // along the shaft
        g.press = g.pointer = ImVec2(a.x + g.axis.x * up, a.y + g.axis.y * up);
        g.face = face;
        g.baseTop = top;
        g.d = Drag{};
        g.previews = 0;
        g.lastRevision = st.docMirror.revision();
        g.prevPane.clear();
        return false;
    }
    if (k == 3) io.AddMouseButtonEvent(0, true);
    if (k < 6) return false;
    const int m = k - 6;
    const double lift = pathAt(m);
    g.pointer = ImVec2(g.press.x + g.axis.x * static_cast<float>(lift),
                       g.press.y + g.axis.y * static_cast<float>(lift));
    g.depth = g.depth0 + lift;
    g.dragging = m > 2 && m <= kMoveFrames;
    if (m == kMoveFrames / 3) g.shoot = std::string(face.name) + "_mid";
    if (m == kMoveFrames + 20) io.AddMouseButtonEvent(0, false);
    return m > kMoveFrames + 24;
}

void finishDrag(const char* name) {
    Drag& d = g.d;
    const auto pct = [](std::vector<double> v, double p) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))];
    };
    const double live = d.moving ? 100.0 * d.changes / d.moving : 0.0;
    g.report["drags"][name] = {
        {"moving_frames", d.moving}, {"frames_shown_live_pct", live},
        {"longest_stale_frames", d.longestStale}, {"engine_previews", g.previews},
        {"lag_mm_median", pct(d.errors, 0.5)}, {"lag_mm_p95", pct(d.errors, 0.95)},
        {"view_shift_px", d.viewShift}, {"left_pane_flash_frames", d.paneFrames},
        {"frame_ms_median", pct(d.frameMs, 0.5)}, {"frame_ms_p95", pct(d.frameMs, 0.95)},
        {"frame_ms_max", pct(d.frameMs, 1.0)}};
    expect(live > 90.0, "the model followed the pointer on only " + std::to_string(live) + "% of frames");
    expect(d.viewShift < 1.5, "the view shifted by " + std::to_string(d.viewShift) + " px");
    // A slow engine may be announced once, and that taken back.
    expect(d.paneFrames <= 2, "the left pane flashed on " + std::to_string(d.paneFrames) + " frames");
}

bool readPane(int width, int height) {
    const ImGuiWindow* w = ImGui::FindWindowByName("FeatureManager##LeftPane");
    if (!w) return false;
    const ImVec2 origin = ImGui::GetMainViewport()->Pos;
    const int x0 = std::clamp(static_cast<int>(w->Pos.x - origin.x) + 2, 0, width);
    const int x1 = std::clamp(static_cast<int>(w->Pos.x - origin.x + w->Size.x) - 2, 0, width);
    const int y0 = std::clamp(static_cast<int>(w->Pos.y - origin.y) + 2, 0, height);
    const int y1 = height;   // down to the status bar, which reports rebuilds under the column
    if (x1 <= x0 || y1 <= y0) return false;
    g.paneW = x1 - x0;
    g.paneH = y1 - y0;
    g.pane.resize(static_cast<size_t>(g.paneW) * g.paneH * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x0, height - y1, g.paneW, g.paneH, GL_RGBA, GL_UNSIGNED_BYTE, g.pane.data());
    return true;
}

void savePng(const std::vector<unsigned char>& px, int w, int h, const std::string& name) {
    const size_t row = static_cast<size_t>(w) * 4;
    std::vector<unsigned char> flip(px.size());
    for (int y = 0; y < h; ++y) std::memcpy(&flip[y * row], &px[(h - 1 - y) * row], row);
    for (size_t i = 3; i < flip.size(); i += 4) flip[i] = 255;
    stbi_write_png((g.dir + "/" + name + ".png").c_str(), w, h, 4, flip.data(), w * 4);
}

void measure(AppState& st, int width, int height) {
    Drag& d = g.d;
    if (st.docMirror.revision() != g.lastRevision) {
        g.lastRevision = st.docMirror.revision();
        ++g.previews;
    }
    const double target = g.baseTop + g.face.side * g.face.gain * (g.depth - g.depth0);
    const double shown = shownFace(st, g.face.fid, g.face.sketchZ, g.face.side);
    // The arrow moves in whole pixels and the picture is a frame behind it: the face stands still
    // only when the pointer has left it more than two pixels back.
    const double pixel = g.face.gain / std::hypot(g.axis.x, g.axis.y);
    if (std::fabs(shown - d.lastShown) > 1e-4) {
        ++d.moving;
        ++d.changes;
        d.stale = 0;
        d.lastTarget = target;
    } else if (std::fabs(target - d.lastTarget) > 2.0 * pixel) {
        ++d.moving;
        d.longestStale = std::max(d.longestStale, ++d.stale);
    }
    d.errors.push_back(std::fabs(target - shown));
    d.lastShown = shown;
    ImVec2 corner;
    if (project(st, -g.half, -g.half, 0, corner)) {
        if (d.anchor.x < 0) d.anchor = corner;
        d.viewShift = std::max(d.viewShift, static_cast<double>(std::hypot(corner.x - d.anchor.x,
                                                                          corner.y - d.anchor.y)));
    }
    if (g.skipPane > 0) { --g.skipPane; return; }
    if (!g.pixels || !readPane(width, height)) return;
    if (g.prevPane.size() == g.pane.size()) {
        // Bands of rows that changed. The depth field is the one that is meant to.
        const size_t row = static_cast<size_t>(g.paneW) * 4;
        const int gap = static_cast<int>(12.0f * ui::uiScale);
        int bands = 0, tallest = 0, top = 0, last = -gap - 1;
        for (int y = 0; y < g.paneH; ++y)
            for (size_t x = 0; x < row; ++x)
                if (std::abs(g.pane[y * row + x] - g.prevPane[y * row + x]) > 40) {
                    if (y - last > gap) { ++bands; top = y; }
                    last = y;
                    tallest = std::max(tallest, y - top);
                    break;
                }
        if (bands > 1 || tallest > 40.0f * ui::uiScale) {
            ++d.paneFrames;
            if (g.savedPane < 6) {
                savePng(g.prevPane, g.paneW, g.paneH, "flash" + std::to_string(g.savedPane) + "_a");
                savePng(g.pane, g.paneW, g.paneH, "flash" + std::to_string(g.savedPane) + "_b");
                ++g.savedPane;
            }
        }
    }
    g.prevPane.swap(g.pane);
}

}  // namespace

void featureDragTick(AppState& st) {
    if (!g.init) {
        g.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        g.want = st.shot && mode && std::strcmp(mode, "featuredrag") == 0;
        if (!g.want) return;
        // Another window taking the focus would let go of the button and end the drag early.
        ImGui::GetIO().ConfigDebugIgnoreFocusLoss = true;
        if (const char* v = std::getenv("CHUDWARE_FEATUREDRAG_HOLES")) g.holes = std::max(6, std::atoi(v));
        if (const char* v = std::getenv("CHUDWARE_FEATUREDRAG_PIXELS")) g.pixels = std::atoi(v) != 0;
        const char* out = std::getenv("CHUDWARE_FEATUREDRAG_OUT");
        const char* repo = std::getenv("CHUDWARE_REPO");
        g.dir = out && *out ? std::string(out) : std::string(repo ? repo : ".") + "/scratch/featuredrag";
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(g.dir), ec);
        g.report = {{"scenario", "featuredrag"}, {"holes", g.holes * g.holes}, {"errors", Json::array()}};
        g.started = Clock::now();
        st.showFeatureTree = true;
        st.activeWorkspace = AppState::Workspace::Model;
        st.shotWorkspacePin = static_cast<int>(AppState::Workspace::Model);
    }
    if (!g.want || g.done) return;
    ui::anim::requestFrames();
    if (g.dragging) g.d.frameMs.push_back(msSince(g.lastTick));
    g.lastTick = Clock::now();
    g.dragging = false;
    if (!st.workerStarted || st.frame < 5) {
        if (msSince(g.started) > 180000.0) fail("the engine did not start");
        return;
    }
    auto* pm = st.propertyManager;
    if (!pm) { fail("no property manager"); return; }
    // Headless backends report an absent mouse between injected gestures.
    if (g.pointer.x >= 0) ImGui::GetIO().AddMousePosEvent(g.pointer.x, g.pointer.y);

    const EditCase& edited = g.edits[std::min(g.editing, std::size(g.edits) - 1)];
    switch (g.step) {
    case Build:
        if (build(st)) enter("warmup", Warmup);
        return;
    case Warmup:   // application startup is still loading things for a few seconds
        if (!settled(st) || msSince(g.requested) < 4000.0) return waiting("the part");
        enter("open_create", OpenCreate);
        return;
    case OpenCreate:
        if (g.sub == 0) {
            if (!pm->openForCommand(st, "extrude_boss")) return fail("the Extrude form did not open");
            pm->setProfilePicks(st, {region(g.bossSketch)});
            pm->endProfileSelection();
            if (!pm->dragSetDim("depth", kBossHeight)) return fail("the form has no depth");
            g.sub = 1;
        }
        if (!pm->hasPreviewTarget() || pm->previewPending() || !settled(st, 20))
            return waiting("the first preview");
        g.bossFid = pm->targetId();
        g.depth0 = kBossHeight;
        enter("create", DragCreate);
        return;
    case OpenEdit:
        if (g.sub == 0) {
            if (!pm->openForEdit(st, edited.fid)) return fail("Edit Feature did not open");
            pm->endProfileSelection();
            // One edit first: the preview then stops at this feature, its face in the clear.
            if (!pm->dragSetDim("depth", edited.depth)) return fail("the form has no depth");
            g.sub = 1;
        }
        if (pm->previewPending() || !settled(st, 20)) return waiting("the first preview");
        g.depth0 = edited.depth;
        enter(edited.name, DragEdit);
        return;
    case DragCreate:
    case DragEdit: {
        const bool edit = g.step == DragEdit;
        const EditCase face = edit ? edited : EditCase{"create", 0, 0, kPlateHeight, kBossHeight, 1, 1, g.bossFid};
        if (!dragArrow(st, face)) return;
        finishDrag(face.name);
        enter(edit ? "accept_edit" : "accept_create", edit ? AcceptEdit : AcceptCreate);
        return;
    }
    case AcceptCreate:
    case AcceptEdit: {
        const bool edit = g.step == AcceptEdit;
        if (g.sub == 0) {
            if (pm->previewPending() || !settled(st)) return waiting("the last preview");
            const double got = depthOf(st, g.face.fid);
            double form = 0.0;
            pm->dragGetDim("depth", form);
            g.report["drags"][g.face.name]["released_depth"] = {got, g.depth};
            expect(std::fabs(got - g.depth) < 0.6, "released at " + std::to_string(g.depth) +
                                                   " mm but the document holds " + std::to_string(got) +
                                                   ", the form " + std::to_string(form) + " " + pm->previewError());
            // Keep the boss (OK), throw the edits away (Cancel).
            if (edit) pm->cancelEditsAsync(st);
            g.sub = 1;
            g.idle = 0;
            return;
        }
        if (g.sub == 1) {
            if (!edit) {
                const Json* ok = scenario_detail::shotItem("##pm_ok");
                if (!ok) return waiting("the OK button");
                g.pointer = scenario_detail::shotPoint(*ok);
                const int k = ++g.idle;
                if (k == 3) ImGui::GetIO().AddMouseButtonEvent(0, true);
                if (k == 5) ImGui::GetIO().AddMouseButtonEvent(0, false);
                if (k < 6) return;
            }
            g.sub = 2;
            g.idle = 0;
            return;
        }
        if (g.sub == 2) {
            if (pm->active() || !settled(st, 20)) {
                const std::string what = "the form to close (open " + std::to_string(pm->active()) +
                    ", accepting " + std::to_string(pm->acceptPending()) + ", previewing " +
                    std::to_string(pm->previewPending()) + ", rebuilds " +
                    std::to_string(st.rebuildsInFlight) + ", mesh revision " +
                    std::to_string(st.committedMeshRevision) + " of " +
                    std::to_string(st.docMirror.revision()) + ") " + pm->previewError();
                return waiting(what.c_str());
            }
            g.shoot = std::string(g.face.name) + "_done";
            g.sub = 3;
            return;
        }
        if (edit) {
            expect(std::fabs(depthOf(st, edited.fid) - (edited.depth - 1.0)) < 1e-6,
                   "Cancel did not restore the depth");
            ++g.editing;
        }
        if (g.editing == std::size(g.edits)) enter("finish", Finish);
        else enter("open_edit", OpenEdit);
        return;
    }
    default:
        g.done = true;
    }
}

bool featureDragEndFrame(AppState& st, int width, int height, bool& breakLoop) {
    if (!g.want) return false;
    if (g.dragging) measure(st, width, height);
    if (!g.shoot.empty()) {
        std::vector<unsigned char> px(static_cast<size_t>(width) * height * 4);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
        savePng(px, width, height, g.shoot);
        g.shoot.clear();
        g.prevPane.clear();
        g.skipPane = 5;
    }
    ++st.frame;
    glfwSwapBuffers(st.win);
    if (g.done) {
        g.report["ok"] = !g.failed;
        g.report["seconds"] = msSince(g.started) / 1000.0;
        std::ofstream out(std::filesystem::u8path(g.dir + "/report.json"), std::ios::trunc);
        out << g.report.dump(2) << '\n';
        out.close();
        std::printf("featuredrag: report -> %s/report.json ok=%d\n", g.dir.c_str(), (int)!g.failed);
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
