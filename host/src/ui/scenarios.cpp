// Frame dispatch and shared screenshot helpers. See scenarios.h for the scenario contract.
#include "scenarios_internal.h"
#include "scenarios.h"
#include "docstall_scenario.h"
#include "memsoak_scenario.h"
#include "sketchstall_scenario.h"
#include "featuredrag_scenario.h"
#include "ui/feature_tree.h"
#include "../core/app_state.h"
#include "../app_commands.h"
#include "../core/frame_stats.h"
#include "../renderer.h"
#include "../render/splat_renderer.h"
#include "cam/cam_panel.h"
#include "asm_panels.h"
#include "camera_anim.h"
#include "evaluate_dialogs.h"
#include "manufacture/manufacture_panel.h"
#include "property_manager.h"
#include "sim_manager.h"
#include "sketch_mode.h"
#include "sketch3d_mode.h"
#include "ui_audit.h"
#include "viewport_panel.h"
#include "layout.h"
#include "sim/sim_scene.h"
#include "../ui_theme.h"
#include "../render/id_pass.h"
#include "firmware/fw_workspace.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "stb_image_write.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace scenario_detail {

void swapScenarioFrame(GLFWwindow* win) {
    core::framestats::Scope timing("swap");
    glfwSwapBuffers(win);
    core::framestats::markSwap(timing.elapsedMs());
}

// Read the current GL_BACK buffer, flip it vertically, and write it as an RGBA PNG to `path`
// (and `mirrorPath` when given). A null path skips that write; the readback still happens,
// matching the former inline capture blocks.
bool writeBackbufferPng(const char* path, int dw, int dh, const char* mirrorPath) {
    std::vector<unsigned char> px(dw * dh * 4);
    glReadBuffer(GL_BACK);
    glReadPixels(0, 0, dw, dh, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    std::vector<unsigned char> flip(dw * dh * 4);
    for (int y = 0; y < dh; ++y)
        std::memcpy(&flip[(dh - 1 - y) * dw * 4], &px[y * dw * 4], dw * 4);
    const bool primary = !path || stbi_write_png(path, dw, dh, 4, flip.data(), dw * 4) != 0;
    const bool mirror = !mirrorPath || stbi_write_png(mirrorPath, dw, dh, 4, flip.data(), dw * 4) != 0;
    return primary && mirror;
}

// Use the exact published image rectangle and last renderer camera, including lens shift.
// The invisible input item covers only the content; it is not the full-bleed image origin.
bool sceneShotViewport(AppState& st, ui::simscene::ViewportCtx& vp) {
    if (!st.renderer || !ui::viewportBackdrop().valid()) return false;
    vp.cam = st.renderer->camera();
    vp.imgMin = ui::viewportBackdrop().screenMin;
    vp.imgMax = ui::viewportBackdrop().screenMax;
    vp.vw = vp.cam.vpWidth; vp.vh = vp.cam.vpHeight;
    return vp.vw > 0 && vp.vh > 0;
}

bool sceneShotPoint(AppState& st, const float world[3], ImVec2& screen) {
    ui::simscene::ViewportCtx vp;
    ImVec2 lo, hi;
    return sceneShotViewport(st, vp) && ui::viewportClearRect(lo, hi) &&
        ui::simscene::worldToScreen(vp, world, screen) &&
        screen.x > lo.x + 16 && screen.x < hi.x - 16 &&
        screen.y > lo.y + 36 && screen.y < hi.y - 36;
}

// Compare projected geometry against a same-row background sample (the studio
// background has a vertical gradient). The piping checks use the scene FBO so
// chrome cannot count as pipe. Catalog proof can instead sample the composed
// backbuffer, i.e. the exact image saved by the screenshot, within the clear rect.
nlohmann::json sceneShotPixels(AppState& st, const std::vector<std::array<float, 3>>& points,
                               bool composed, std::vector<size_t>* visibleIndices) {
    ui::simscene::ViewportCtx vp;
    ImVec2 lo, hi;
    if (!sceneShotViewport(st, vp) || !ui::viewportClearRect(lo, hi))
        return {{"ok", false}, {"reason", "no_rendered_viewport"}};
    int w = vp.cam.ssWidth, h = vp.cam.ssHeight;
    if (composed) glfwGetFramebufferSize(st.win, &w, &h);
    if (w <= 0 || h <= 0) return {{"ok", false}, {"reason", "empty_framebuffer"}};
    std::vector<unsigned char> pixels(static_cast<size_t>(w) * h * 4);
    GLint oldPackBuffer = 0, oldAlignment = 0, oldRowLength = 0, oldSkipRows = 0, oldSkipPixels = 0;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPackBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &oldAlignment);
    glGetIntegerv(GL_PACK_ROW_LENGTH, &oldRowLength);
    glGetIntegerv(GL_PACK_SKIP_ROWS, &oldSkipRows);
    glGetIntegerv(GL_PACK_SKIP_PIXELS, &oldSkipPixels);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    GLint oldReadFbo = 0, oldReadBuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &oldReadFbo);
    if (composed) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glGetIntegerv(GL_READ_BUFFER, &oldReadBuffer);
        glReadBuffer(GL_BACK);
    } else {
        st.renderer->beginOverlay();
        glGetIntegerv(GL_READ_BUFFER, &oldReadBuffer);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
    }
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glReadBuffer(oldReadBuffer);
    if (!composed) st.renderer->endOverlay(false);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, oldReadFbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPackBuffer);
    glPixelStorei(GL_PACK_ALIGNMENT, oldAlignment);
    glPixelStorei(GL_PACK_ROW_LENGTH, oldRowLength);
    glPixelStorei(GL_PACK_SKIP_ROWS, oldSkipRows);
    glPixelStorei(GL_PACK_SKIP_PIXELS, oldSkipPixels);
    const auto* mainVp = ImGui::GetMainViewport();
    auto pixel = [&](float x, float y) {
        const int ix = composed
            ? std::clamp((int)((x - mainVp->Pos.x) * w / mainVp->Size.x), 0, w - 1)
            : std::clamp((int)((x - vp.imgMin.x) * w / vp.vw), 0, w - 1);
        const int iy = composed
            ? std::clamp(h - 1 - (int)((y - mainVp->Pos.y) * h / mainVp->Size.y), 0, h - 1)
            : std::clamp(h - 1 - (int)((y - vp.imgMin.y) * h / vp.vh), 0, h - 1);
        return &pixels[(static_cast<size_t>(iy) * w + ix) * 4];
    };
    int different = 0, sampled = 0, patches = 0, visiblePatches = 0;
    for (size_t index = 0; index < points.size(); ++index) {
        const auto& p = points[index];
        ImVec2 s;
        if (!sceneShotPoint(st, p.data(), s)) continue;
        ++patches;
        const int before = different;
        for (int y = -8; y <= 8; ++y) for (int x = -8; x <= 8; ++x) {
            const auto* a = pixel(s.x + x, s.y + y);
            const auto* b = pixel(lo.x + 4, s.y + y);
            int delta = 0;
            for (int c = 0; c < 3; ++c) delta = std::max(delta, std::abs(int(a[c]) - int(b[c])));
            ++sampled;
            if (delta > 24) ++different;
        }
        if (different - before >= 20) {
            ++visiblePatches;
            if (visibleIndices) visibleIndices->push_back(index);
        }
    }
    return {{"ok", patches > 0 && different >= 40}, {"foreground_pixels", different},
            {"sampled_pixels", sampled}, {"projected_patches", patches}, {"visible_patches", visiblePatches},
            {"clear_rect", {lo.x, lo.y, hi.x, hi.y}},
            {"source", composed ? "composited_backbuffer" : "rendered_viewport_fbo"}};
}

double pipingNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

ShotNavigation g_simNavigation;

bool shotLabel(const nlohmann::json& item, const char* label) {
    const auto& raw = item["label"].get_ref<const std::string&>();
    const size_t length = std::strlen(label);
    return raw == label || (raw.size() > length && raw.compare(0, length, label) == 0 &&
                           raw.compare(length, 2, "##") == 0);
}

const nlohmann::json* shotItem(const char* label, bool visibleOnly,
                               const char* window) {
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("enabled", true)) continue; // disabled controls are evidence, never pointer targets
        if (!shotLabel(item, label)) continue;
        const auto& name = item["window"].get_ref<const std::string&>();
        if (window && name.find(window) == std::string::npos) continue;
        if (visibleOnly) {
            if (!item.value("visible", false)) continue;
            const auto& r = item["rect"];
            if (r[2].get<float>() - r[0].get<float>() < 6.0f ||
                r[3].get<float>() - r[1].get<float>() < 6.0f) continue;
            // A tall field showing only a strip at the pane's edge sits under the scroll hint and
            // never gets the pointer: scroll on until a usable part of it is in view.
            const auto& full = item["full_rect"];
            if (full[3].get<float>() - full[1].get<float>() > 60.0f &&
                r[3].get<float>() - r[1].get<float>() < 24.0f) continue;
        }
        return &item;
    }
    return nullptr;
}

ImVec2 shotPoint(const nlohmann::json& item) {
    const auto& r = item["rect"];
    const float x = (r[0].get<float>() + r[2].get<float>()) * 0.5f;
    const float y = (r[1].get<float>() + r[3].get<float>()) * 0.5f;
    return ImVec2(x, y);
}

void shotScrollTo(const char* label, const char* window, bool frameWholeItem,
                  const nlohmann::json* exact) {
    auto& N = g_simNavigation;
    const std::string key = std::string(label) + (exact ? std::to_string(exact->value("id", 0u)) : "");
    if (N.target != key) { N = ShotNavigation(); N.target = key; }
    if (N.wheels >= 200) return;  // Existing step deadlines report the bounded search failure.
    const auto* target = exact ? exact : shotItem(label, false, window);
    const nlohmann::json* pane = nullptr;
    size_t depth = 0;
    std::vector<const nlohmann::json*> scan;
    // An open popup holds the control when the page under it does not.
    const auto& windows = ui::audit::observedWindows();
    const auto isPopup = [](const nlohmann::json& w) {
        return w["window"].get_ref<const std::string&>().rfind("##Popup_", 0) == 0;
    };
    const bool popup = !target && std::any_of(windows.begin(), windows.end(), [&](const nlohmann::json& w) {
        return isPopup(w) && w.value("wheel_enabled", false) && w.value("scroll_max_y", 0.0f) > 0.0f;
    });
    for (const auto& w : windows) {
        if (!w.value("wheel_enabled", false) || w.value("scroll_max_y", 0.0f) <= 0.0f) continue;
        const auto& name = w["window"].get_ref<const std::string&>();
        if (target) {
            const auto& owner = (*target)["window"].get_ref<const std::string&>();
            if (owner != name && (owner.size() <= name.size() ||
                owner.compare(0, name.size(), name) != 0 || owner[name.size()] != '/')) continue;
            // A pane already at its end leaves the rest of the way to the pane around it.
            const auto& r = (*target)["full_rect"];
            const auto& clip = w["rect"];
            const bool up = r[1].get<float>() < clip[1].get<float>();
            const float at = w.value("scroll_y", 0.0f);
            if (up ? at <= 0.5f : at >= w.value("scroll_max_y", 0.0f) - 0.5f) continue;
        } else if (popup) {
            if (!isPopup(w)) continue;
        } else if (window && (name.find(window) != std::string::npos ||
                   (std::strstr(window, "##ai_") && name.find("##tab_") != std::string::npos))) {
            // Scan the requested editor or its Settings scroll body for unsubmitted controls.
        } else if (name.find("SimulationManager") == std::string::npos &&
                   name.find("Firmware") == std::string::npos &&
                   name.find("firmware") == std::string::npos) continue;
        // With a submitted target use its nearest scrolling ancestor.
        if (!target) scan.push_back(&w);
        else if (!pane || name.size() > depth) {
            pane = &w;
            depth = name.size();
        }
    }
    // Without one, scan the panes in turn, the one with the most to scroll first: at a large text
    // size a form scrolls inside a pane that does too.
    if (!scan.empty()) {
        std::stable_sort(scan.begin(), scan.end(), [](const nlohmann::json* a, const nlohmann::json* b) {
            return a->value("scroll_max_y", 0.0f) > b->value("scroll_max_y", 0.0f);
        });
        pane = scan[(size_t)(N.wheels / 40) % scan.size()];
    }
    // Half steps while searching, so a strip shorter than a full one skips no control.
    const float pace = target ? 1.0f : 0.5f;
    if (!pane) return;
    const ImGuiID id = (*pane)["id"].get<ImGuiID>();
    if (N.window != id) { N.window = id; N.direction = -1.0f; N.ticks = 0; }
    const float y = pane->value("scroll_y", 0.0f), max = pane->value("scroll_max_y", 0.0f);
    float wheel = N.direction;
    if (target) {
        const auto& r = (*target)["full_rect"];
        const auto& clip = (*pane)["rect"];
        N.direction = r[1].get<float>() < clip[1].get<float>() ? 1.0f : -1.0f;
        wheel = N.direction;
        if (frameWholeItem) {
            // Fine alignment still uses real wheel input, with the submitted ancestor's actual
            // ImGui wheel displacement. Whole-field capture must not oscillate in full wheel steps.
            const float step = pane->value("wheel_step_y", 0.0f);
            if (step <= 0.0f) return;
            const float delta = (r[1].get<float>() + r[3].get<float>() -
                                 clip[1].get<float>() - clip[3].get<float>()) * 0.5f;
            wheel = std::max(-1.0f, std::min(1.0f, -delta / step));
        }
    } else if (y >= max - 0.5f) wheel = N.direction = 1.0f;
    else if (y <= 0.5f) wheel = N.direction = -1.0f;
    // Hover the observed scrollbar, not an independently scrolling child JSON editor.
    const auto& wheelPoint = (*pane)["wheel_point"];
    const ImVec2 center(wheelPoint[0].get<float>(), wheelPoint[1].get<float>());
    ImGuiIO& io = ImGui::GetIO();
    // Hover on one frame before wheeling; ImGui routes the wheel using the hovered window.
    io.AddMousePosEvent(center.x, center.y);
    if (N.ticks++ % 4 != 1) return;
    io.AddMouseWheelEvent(0.0f, wheel * pace);
    ++N.wheels;
    if (N.evidence.size() >= 64) N.evidence.erase(N.evidence.begin());
    N.evidence.push_back({{"target", label}, {"window", (*pane)["window"]},
                         {"scroll_y", y}, {"scroll_max_y", max}, {"wheel", wheel},
                         {"hover", {center.x, center.y}}});
}

nlohmann::json shotNavigationEvidence() {
    return {{"target", g_simNavigation.target}, {"wheel_events", g_simNavigation.wheels},
            {"scrolls", g_simNavigation.evidence}, {"windows", ui::audit::observedWindows()},
            {"items", ui::audit::observedItems()}};
}

// CHUDWARE_SHOT=fea / flow bookkeeping (file-local so scenarios.h stays untouched). Waits are
// wall-clock bounded; a failure prints "<tag>: FAILED [code] detail", still captures the frame,
// then exits non-zero (studyShotExit) like simaudit.
struct StudyShot {
    std::string docId;       // the part this scenario built; it must stay the active document
    double t0 = 0.0;         // scenario start
    double stepStart = 0.0;  // start of the current bounded wait
    double lastTry = 0.0;    // last sim_run attempt
    double idleSince = 0.0;  // first moment the run was seen not running without a result (0 = n/a)
    int studyBefore = 0;
    bool failed = false;
};
static StudyShot g_feaShot, g_flowShot;
static SceneShotInput g_flowClick;
static std::string flowShotRoute() {
    const char* route = std::getenv("CHUDWARE_SHOT_FLOW");
    return route ? route : "";
}
static float flowShotSpeed() {  // m/s; 10 is refused by the built-in solver
    const char* speed = std::getenv("CHUDWARE_SHOT_FLOW_SPEED");
    return speed ? (float)std::atof(speed) : 10.0f;
}

static void studyShotFail(StudyShot& S, const char* tag, const char* code, const std::string& detail) {
    std::printf("%s: FAILED [%s] %s\n", tag, code, detail.c_str());
    std::fflush(stdout);
    S.failed = true;
}

// After the final capture: a failed scenario exits non-zero (the CHUDWARE_IDAUDIT summary first).
static void studyShotExit(const StudyShot& S) {
    if (!S.failed) return;
    ui::audit::idAuditFinish();
    std::fflush(nullptr);
    core::framestats::flushReport();
    std::_Exit(EXIT_FAILURE);
}

// New part with one centred box, created through the same path as the tree toolbar's New Part
// (the tab and its DocSession exist before the first mesh load binds to it). "" on success.
static std::string studyShotBox(AppState& st, StudyShot& S, const char* name, double l, double w, double h,
                         int& revision) {
    std::string err;
    if (!st.docMirror.newPart(st.worker, err)) return "new part: " + err;
    st.clearViewportForNewDoc();
    st.addDocTab(/*isAssembly=*/false);
    S.docId = st.docMirror.docId();
    auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
    nlohmann::json ops = nlohmann::json::array();
    ops.push_back({{"op", "add_feature"}, {"feature", {
        {"type", "box"}, {"name", name},
        {"params", {{"length", dim(l)}, {"width", dim(w)}, {"height", dim(h)}}},
        {"centered", true}}}});
    auto r = st.docMirror.applyOps(st.worker, ops);
    revision = r.revision;
    if (!r.ok) return "box: " + r.error_message;
    if (!r.aicm_path.empty()) {
        std::string le;
        if (!st.loadDocMesh(r.aicm_path, le)) return "box mesh: " + le;
    }
    return "";
}

// The scenario's part is active, its Simulation manager is seated and the engine is idle
// (newStudy / run refuse while an RPC is in flight). Fails after `timeoutS`.
static bool studyShotReady(AppState& st, StudyShot& S, const char* tag, double timeoutS) {
    if (st.docMirror.docId() != S.docId) {
        studyShotFail(S, tag, "doc_switched",
                      "the active document changed to '" + st.docMirror.docId() + "' (expected " +
                          S.docId + ")");
        return false;
    }
    // Setup commands are refused while the study list reloads (after a new study or part edit),
    // so an idle engine alone is not enough.
    const auto context = ui::commandContext(st);
    if (st.simManager && !st.rpc.busy() && !context.studyListPending &&
        !context.simCreationPending && context.studyFactsCurrent)
        return true;
    if (pipingNow() - S.stepStart > timeoutS)
        studyShotFail(S, tag, "engine_busy",
                      std::string(st.simManager ? "the engine or study list stayed busy"
                                    : "no Simulation manager") +
                          " for " + std::to_string((int)timeoutS) + " s");
    return false;
}

// One sim_run attempt every 0.5 s until the run starts (`started`) or `timeoutS` passes; the
// refusal the SimManager logged is the failure detail. True once started.
static bool studyShotRun(AppState& st, StudyShot& S, const char* tag, double timeoutS,
                  const std::function<bool()>& started) {
    const double now = pipingNow();
    if (now - S.lastTry < 0.5) return false;
    S.lastTry = now;
    if (!st.rpc.busy()) {
        st.simManager->handleCommand(st, "sim_run");
        if (started()) return true;
    }
    if (now - S.stepStart > timeoutS)
        studyShotFail(S, tag, "run_refused",
                      st.rpc.busy() ? std::string("the engine stayed busy") : saRunRefusal(st));
    return false;
}

}  // namespace scenario_detail

namespace ui {

using namespace scenario_detail;

void ScenarioRunner::tick(AppState& st) {
    // CHUDWARE_IDAUDIT=1: whole-run ImGui ID-conflict detection under any CHUDWARE_SHOT scenario.
    ui::audit::idAuditAutoStart();

    // ---------- manufacturing operator scenario (CHUDWARE_SHOT=manufacture) ----------
    // A hardware-free mirror fixture exercises the explicit Offline banner,
    // capability truth, stale/last-good telemetry, Stage-2 verdicts and a named
    // waiver. Reassert the workspace because startup document restoration may
    // otherwise pull a non-model shot back to Model.
    static bool manufactureInit = false;
    static bool manufactureShot = false;
    if (!manufactureInit) {
        manufactureInit = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        manufactureShot = st.shot && mode && std::strcmp(mode, "manufacture") == 0;
        if (manufactureShot) seedManufactureScenario(st);
    }
    if (manufactureShot) {
        st.showRibbon = true;
        st.ribbonTab = AppState::RT_Manufacture;
        st.activeWorkspace = AppState::Workspace::Manufacture;
    }

    // ---------- C17 M1 integration scenario (CHUDWARE_SHOT=m1) ----------
    // Frame-driven state machine: each step issues scripted ops through the REAL worker
    // (DocMirror), loads the rebuilt mesh, and requests a screenshot into scratch/m1_shots/.
    // Steps: New Part -> Box 60x40x10 -> Fillet r=4 (2 picked vertical edges) -> Shell t=2
    // (remove top face) -> edit Fillet r=8 (cached rebuild assertion) -> save + reopen.
    // The capture itself happens in endFrame() when m1Capture is non-empty.
    if (st.wantM1 && st.workerStarted && !st.m1ShotDone) {
        // Use a private output override when requested; the default stays repo-relative.
        if (!m1DirReady) {
            m1DirReady = true;
            const char* repo = std::getenv("CHUDWARE_REPO");
            std::string base = repo ? std::string(repo) : std::string(".");
            const char* out = std::getenv("CHUDWARE_M1_SHOT_OUT");
            m1SavePath = out && *out ? std::string(out) : base + "/scratch/m1_shots";
            // W1-B (item 12): create the output dir robustly. The old code left a dead `mk`
            // variable and never actually created the dir, so captures silently failed when it
            // was missing; an earlier ad-hoc string join also produced the malformed stray dir
            // `CUsers...scratch` in the repo root. Use std::filesystem on the joined path.
            std::error_code ec; std::filesystem::create_directories(m1SavePath, ec);
        }
        auto loadMesh = [&](const core::OpsResponse& r) {
            std::string error;
            if (!r.ok || r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, error)) {
                std::fprintf(stderr, "m1: mesh load failed: %s %s\n",
                             r.error_message.c_str(), error.c_str());
                std::fflush(nullptr);
                core::framestats::flushReport();
                std::_Exit(EXIT_FAILURE);
            }
        };
        auto statusMs = [](const core::OpsResponse& r, const std::string& fid) -> double {
            if (!r.feature_status.is_array()) return -1.0;
            for (const auto& s : r.feature_status)
                if (s.is_object() && s.value("id", std::string()) == fid)
                    return s.value("ms", -1.0);
            return -1.0;
        };
        // Find vertical edges (axis ~ +Z) by resolving each edge topo id.
        auto verticalEdges = [&](int wantN) {
            std::vector<nlohmann::json> out;
            for (int tid = 1; tid <= 12 && (int)out.size() < wantN; ++tid) {
                std::string serr;
                std::string s = st.docMirror.resolvePick(st.worker, 1, "edge", tid, serr);
                if (s.empty()) continue;
                try {
                    nlohmann::json o = nlohmann::json::parse(s);
                    if (o.contains("axis") && o["axis"].is_array() && o["axis"].size() == 3 &&
                        std::fabs(o["axis"][2].get<double>()) > 0.9)
                        out.push_back(o);
                } catch (...) {}
            }
            return out;
        };
        // Find the top face (max centroid z) by resolving face topo ids.
        auto topFace = [&]() -> nlohmann::json {
            nlohmann::json best; double bestZ = -1e30;
            for (int tid = 1; tid <= 40; ++tid) {
                std::string serr;
                std::string s = st.docMirror.resolvePick(st.worker, 1, "face", tid, serr);
                if (s.empty()) break;
                try {
                    nlohmann::json o = nlohmann::json::parse(s);
                    if (!o.contains("centroid")) continue;
                    double z = o["centroid"][2].get<double>();
                    if (z > bestZ) { bestZ = z; best = o; }
                } catch (...) {}
            }
            return best;
        };
        // Settle gate: after a step runs its ops we wait a few frames so the viewport + tree
        // repaint before capturing. m1Settle counts those frames.
        const int kSettle = 4;
        if (m1Settle > 0) { --m1Settle; }
        else if (m1Capture.empty()) {  // only advance when no capture is pending
            std::string err;
            switch (m1Step) {
                case 0: {  // New Part
                    if (st.docMirror.newPart(st.worker, err)) {
                        std::printf("m1: new_part doc_id=%s rev=%d\n",
                                    st.docMirror.docId().c_str(), st.docMirror.revision());
                    } else std::printf("m1: new_part FAILED: %s\n", err.c_str());
                    std::fflush(stdout);
                    m1Capture = m1SavePath + "/m1_01_newpart.png"; m1Settle = kSettle;
                    break;
                }
                case 1: {  // Box 60x40x10
                    nlohmann::json ops = nlohmann::json::array();
                    ops.push_back({{"op","add_feature"},{"feature",{
                        {"type","box"},{"name","Box1"},{"params",{
                            {"length",{{"value",60.0},{"expr",nullptr}}},
                            {"width", {{"value",40.0},{"expr",nullptr}}},
                            {"height",{{"value",10.0},{"expr",nullptr}}},
                            {"centered",true}}}}}});
                    auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
                    std::string boxId = r.id_map.is_object() && r.id_map.contains("$0")
                                      ? r.id_map["$0"].get<std::string>() : "f1";
                    std::printf("m1: box ok=%d rev=%d id=%s ms=%.2f\n",
                                (int)r.ok, r.revision, boxId.c_str(), statusMs(r, boxId));
                    std::fflush(stdout);
                    // C32-A material proof: CHUDWARE_MATERIAL=<plastic|aluminum|steel|brass|dark>
                    // applies the matching RealView preset to body b1 so a headless shot can be
                    // judged for metallic realism (clear env reflection + tinted fresnel).
                    if (const char* mat = std::getenv("CHUDWARE_MATERIAL")) {
                        struct P { const char* k; float m, rough, rgb[3]; };
                        static const P kP[] = {
                            {"plastic",  0.00f, 0.50f, {0.71f, 0.76f, 0.82f}},
                            {"aluminum", 0.90f, 0.35f, {0.83f, 0.85f, 0.88f}},
                            {"steel",    0.85f, 0.25f, {0.56f, 0.58f, 0.62f}},
                            {"brass",    0.95f, 0.30f, {0.80f, 0.62f, 0.28f}},
                            {"dark",     0.90f, 0.45f, {0.16f, 0.17f, 0.19f}},
                        };
                        for (const auto& p : kP) {
                            if (std::strcmp(mat, p.k) == 0) {
                                nlohmann::json mop = nlohmann::json::array();
                                mop.push_back({{"op","set_appearance"},{"id","b1"},
                                    {"color",{p.rgb[0],p.rgb[1],p.rgb[2]}},
                                    {"metallic",p.m},{"roughness",p.rough}});
                                auto rm = st.docMirror.applyOps(st.worker, mop); loadMesh(rm);
                                std::printf("m1: material '%s' applied ok=%d rev=%d\n",
                                            p.k, (int)rm.ok, rm.revision);
                                std::fflush(stdout);
                                break;
                            }
                        }
                    }
                    st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
                    m1Capture = m1SavePath + "/m1_02_box.png"; m1Settle = kSettle;
                    break;
                }
                case 2: {  // Fillet r=4 on two picked vertical edges
                    auto edges = verticalEdges(2);
                    std::printf("m1: picked %zu vertical edges for fillet\n", edges.size());
                    nlohmann::json arr = nlohmann::json::array();
                    for (auto& e : edges) arr.push_back(e);
                    nlohmann::json ops = nlohmann::json::array();
                    ops.push_back({{"op","add_feature"},{"feature",{
                        {"type","fillet"},{"name","Fillet1"},
                        {"params",{{"radius",{{"value",4.0},{"expr",nullptr}}}}},
                        {"refs",{{"edges",arr}}}}}});
                    auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
                    m1FilletId = r.id_map.is_object() && r.id_map.contains("$0")
                               ? r.id_map["$0"].get<std::string>() : "f2";
                    std::printf("m1: fillet ok=%d rev=%d id=%s ms=%.2f\n",
                                (int)r.ok, r.revision, m1FilletId.c_str(),
                                statusMs(r, m1FilletId));
                    std::fflush(stdout);
                    m1Capture = m1SavePath + "/m1_03_fillet.png"; m1Settle = kSettle;
                    break;
                }
                case 3: {  // Shell t=2 remove top face
                    nlohmann::json top = topFace();
                    nlohmann::json remove = nlohmann::json::array();
                    if (top.is_object()) remove.push_back(top);
                    nlohmann::json ops = nlohmann::json::array();
                    ops.push_back({{"op","add_feature"},{"feature",{
                        {"type","shell"},{"name","Shell1"},
                        {"params",{{"thickness",{{"value",2.0},{"expr",nullptr}}}}},
                        {"refs",{{"remove",remove}}}}}});
                    auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
                    std::string shellId = r.id_map.is_object() && r.id_map.contains("$0")
                                        ? r.id_map["$0"].get<std::string>() : "f3";
                    std::printf("m1: shell ok=%d rev=%d id=%s ms=%.2f\n",
                                (int)r.ok, r.revision, shellId.c_str(), statusMs(r, shellId));
                    // Record pre-edit timings for the cached-rebuild assertion.
                    m1FilletMsBeforeEdit = statusMs(r, m1FilletId);
                    m1BoxMsBeforeEdit = statusMs(r, "f1");
                    std::fflush(stdout);
                    m1Capture = m1SavePath + "/m1_04_shell.png"; m1Settle = kSettle;
                    break;
                }
                case 4: {  // Edit Fillet r=8 — cached rebuild: box (f1) cached, fillet+shell recompile
                    // Drive this through the PropertyManager edit path so the form flow is
                    // exercised, then commit via edit_feature.
                    nlohmann::json ops = nlohmann::json::array();
                    ops.push_back({{"op","edit_feature"},{"id",m1FilletId},
                        {"params",{{"radius",{{"value",8.0},{"expr",nullptr}}}}},
                        {"refs",nlohmann::json::object()}});
                    auto r = st.docMirror.applyOps(st.worker, ops); loadMesh(r);
                    double boxAfter = statusMs(r, "f1");
                    double filletAfter = statusMs(r, m1FilletId);
                    std::printf("m1: edit_fillet ok=%d rev=%d fillet_ms=%.2f\n",
                                (int)r.ok, r.revision, filletAfter);
                    std::printf("m1: feature timings box %.2f -> %.2f ms; fillet %.2f -> %.2f ms\n",
                                m1BoxMsBeforeEdit, boxAfter, m1FilletMsBeforeEdit, filletAfter);
                    // Open the PM on the fillet so the screenshot shows the populated edit form.
                    st.propertyManager->openForEdit(st, m1FilletId);
                    std::fflush(stdout);
                    m1Capture = m1SavePath + "/m1_05_edit.png"; m1Settle = kSettle;
                    break;
                }
                case 5: {  // Save .step+ then reopen; assert tree intact (3 features)
                    st.propertyManager->closeIfActive();  // tree returns for the reopen screenshot
                    // Native round-trip: must be the .step+ container extension. doc_open only
                    // treats a path as native (feature tree preserved) when the extension is
                    // exactly ".step+"; a bare ".step" routes to the neutral-import lane, which
                    // drops the parametric tree (rev=0, features=0). Matches the imgui scenario.
                    std::string sp = m1SavePath + "/part.step+";
                    std::string serr;
                    bool saved = st.docMirror.save(st.worker, sp, serr);
                    std::printf("m1: save ok=%d path=%s err=%s\n", (int)saved, sp.c_str(),
                                serr.c_str());
                    bool opened = st.docMirror.open(st.worker, sp, serr);
                    int nfeat = 0;
                    const auto& tr = st.docMirror.tree();
                    if (tr.is_object() && tr.contains("features") && tr["features"].is_array())
                        nfeat = (int)tr["features"].size();
                    std::printf("m1: reopen ok=%d rev=%d features=%d %s\n",
                                (int)opened, st.docMirror.revision(), nfeat,
                                nfeat == 3 ? "(tree intact)" : "(TREE MISMATCH)");
                    std::fflush(stdout);
                    // Adopt the saved mesh, as the normal open path does; never force a rebuild.
                    st.addDocTab(false);
                    std::string meshError;
                    if (!saved || !opened || nfeat != 3 ||
                        !st.docMirror.lastOpenedWarm() || !st.docMirror.lastOpenedCacheHit() ||
                        !st.loadDocMesh(st.docMirror.lastOpenedAicm(), meshError)) {
                        std::fprintf(stderr, "m1: cached reopen failed: %s %s\n",
                                     serr.c_str(), meshError.c_str());
                        std::fflush(nullptr);
                        core::framestats::flushReport();
                        std::_Exit(EXIT_FAILURE);
                    }
                    st.markSaved(st.docMirror.docId(), st.docMirror.revision(), sp);
                    st.applyDocDrivenVisibility(st.docMirror.tree());
                    const int openedTab = st.activeTab;
                    const auto openedDoc = st.docMirror.docId();
                    const auto tabCount = st.docTabs.size();
                    const auto absolutePath =
                        std::filesystem::absolute(std::filesystem::u8path(sp)).generic_u8string();
                    if (!ui::featureTreeOpenPath(st, absolutePath) || st.activeTab != openedTab ||
                        st.docMirror.docId() != openedDoc || st.docTabs.size() != tabCount) {
                        std::fprintf(stderr, "m1: canonical reopen did not reuse the open document\n");
                        std::fflush(nullptr);
                        core::framestats::flushReport();
                        std::_Exit(EXIT_FAILURE);
                    }
                    std::printf("m1: cached mesh restored; canonical reopen reused the active document\n");
                    m1Capture = m1SavePath + "/m1_06_reopen.png"; m1Settle = kSettle;
                    break;
                }
                default:
                    st.m1ShotDone = true;  // scenario complete; loop teardown handles exit
                    std::printf("m1: scenario complete\n");
                    std::fflush(stdout);
                    break;
            }
            if (m1Step <= 5) ++m1Step;
        }
    }

    // ---------- C18 sketch scenario (CHUDWARE_SHOT=sketch) ----------
    // new part -> sketch on plane.top -> corner rect (ops + h/v + fix + 2 dims) -> sketch_enter
    // -> screenshot (entities + status) -> drag a corner + commit -> set width 80->100 -> shot
    // -> exit -> extrude the region depth 10 -> shot of the solid. Per-step captures use the
    // same backbuffer-write mechanism as m1 (sketchCapture).
    // Hold the scenario for a few frames so the dockspace builds + docks the panels before the
    // first (step-0) capture; otherwise the first screenshot lands before the layout exists.
    if (st.wantSketch && st.workerStarted && !st.sketchShotDone && st.frame >= 5) {
        auto* sk = st.sketchMode;
        if (!skDirReady) {
            skDirReady = true;
            const char* repo = std::getenv("CHUDWARE_REPO");
            std::string base = repo ? std::string(repo) : std::string(".");
            skSavePath = base + "/scratch/sketch_shots";
            std::error_code ec; std::filesystem::create_directories(skSavePath, ec);  // W1-B (item 12)
        }
        auto applyOne = [&](const nlohmann::json& op) -> core::OpsResponse {
            return st.docMirror.applyOps(st.worker, nlohmann::json::array({op}));
        };
        const int kSettle = 4;
        if (skSettle > 0) { --skSettle; }
        else if (sketchCapture.empty()) {
            std::string err;
            switch (skStep) {
                case 0: {  // new part + sketch + rect (entities/relations/dims) + enter
                    if (!st.docMirror.newPart(st.worker, err)) {
                        std::printf("sketch: new_part FAILED: %s\n", err.c_str()); std::fflush(stdout);
                        st.sketchShotDone = true; break;
                    }
                    st.clearViewportForNewDoc();
                    st.addDocTab(false);
                    auto r = applyOne({{"op","add_feature"},{"feature",{
                        {"type","sketch"},{"name","Sketch1"},
                        {"refs",{{"plane","plane.top"}}},
                        {"params",{{"entities",nlohmann::json::array()},
                                   {"constraints",nlohmann::json::array()}}}}}});
                    skFid = (r.id_map.is_object() && r.id_map.contains("$0")) ? r.id_map["$0"].get<std::string>() : "f1";
                    // four rect lines, chaining coincident corners via real ids
                    auto addLine = [&](double x1,double y1,double x2,double y2,bool horiz,const std::string& prev)->std::string{
                        nlohmann::json cs = nlohmann::json::array();
                        cs.push_back({{"type",horiz?"horizontal":"vertical"},{"refs",{"$self"}}});
                        if (!prev.empty()) cs.push_back({{"type","coincident"},{"refs",{prev+".p2","$self.p1"}}});
                        auto rr = applyOne({{"op","sketch_add_entity"},{"sketch",skFid},
                            {"entity",{{"type","line"},{"p1",{x1,y1}},{"p2",{x2,y2}}}},{"constraints",cs}});
                        return (rr.id_map.is_object() && rr.id_map.contains("$0")) ? rr.id_map["$0"].get<std::string>() : "";
                    };
                    skL0 = addLine(0,0,80,0,true,"");
                    skL1 = addLine(80,0,80,40,false,skL0);
                    skL2 = addLine(80,40,0,40,true,skL1);
                    skL3 = addLine(0,40,0,0,false,skL2);
                    applyOne({{"op","sketch_add_constraint"},{"sketch",skFid},
                        {"constraint",{{"type","coincident"},{"refs",{skL3+".p2",skL0+".p1"}}}}});
                    applyOne({{"op","sketch_add_constraint"},{"sketch",skFid},
                        {"constraint",{{"type","fix"},{"refs",{skL0+".p1"}}}}});
                    applyOne({{"op","sketch_add_constraint"},{"sketch",skFid},
                        {"constraint",{{"type","distance"},{"refs",{skL0+".p1",skL0+".p2"}},
                                       {"value",{{"value",80.0},{"expr",nullptr}}}}}});
                    auto rH = applyOne({{"op","sketch_add_constraint"},{"sketch",skFid},
                        {"constraint",{{"type","distance"},{"refs",{skL1+".p1",skL1+".p2"}},
                                       {"value",{{"value",40.0},{"expr",nullptr}}}}}});
                    skWidthCid = (rH.id_map.is_object() && rH.id_map.contains("$0")) ? "" : "";
                    // find the width constraint id by scanning the sketch params (it's the
                    // distance on skL0). We re-read the tree to locate it.
                    {
                        const auto& tr = st.docMirror.tree();
                        if (tr.contains("features"))
                          for (auto& f : tr["features"])
                            if (f.value("id",std::string())==skFid && f.contains("params"))
                              for (auto& c : f["params"].value("constraints",nlohmann::json::array()))
                                if (c.value("type",std::string())=="distance" && c.contains("refs") &&
                                    c["refs"].size()==2 && c["refs"][0].get<std::string>()==skL0+".p1")
                                  skWidthCid = c.value("id",std::string());
                    }
                    if (sk) sk->enterForFeature(st, skFid);
                    st.zoom = 1.0f;
                    std::printf("sketch: new sketch %s rect built (width_cid=%s) entered; status=%s\n",
                                skFid.c_str(), skWidthCid.c_str(), sk ? sk->statusLine().c_str() : "?");
                    std::fflush(stdout);
                    sketchCapture = skSavePath + "/sketch_01_enter.png"; skSettle = kSettle;
                    break;
                }
                case 1: {  // drag a corner + commit, then set width 80 -> 100
                    nlohmann::json dres;
                    nlohmann::json dragP = {{"doc_id",st.docMirror.docId()},{"sketch",skFid},
                        {"handle",skL1+".p2"},{"xy",nlohmann::json::array({85.0,45.0})}};
                    st.worker.call("sketch_drag", dragP, dres, err);
                    nlohmann::json cres;
                    nlohmann::json cP = {{"doc_id",st.docMirror.docId()},{"sketch",skFid}};
                    st.worker.call("sketch_drag_commit", cP, cres, err);
                    // resync mirror (commit bumped the revision) then set the width dim
                    st.docMirror.resync(st.worker);
                    if (!skWidthCid.empty())
                        st.docMirror.applyOps(st.worker, nlohmann::json::array({
                            {{"op","sketch_set_dim"},{"sketch",skFid},{"id",skWidthCid},{"value",100.0}}}));
                    nlohmann::json sres;
                    st.worker.call("sketch_solve", {{"doc_id",st.docMirror.docId()},{"sketch",skFid}}, sres, err);
                    if (sk) sk->enterForFeature(st, skFid);  // refresh overlay entities/status
                    std::printf("sketch: drag+commit, width 80->100, re-solved; status=%s dof=%d\n",
                                sk ? sk->statusLine().c_str() : "?", sres.value("dof",-1));
                    std::fflush(stdout);
                    sketchCapture = skSavePath + "/sketch_02_dim.png"; skSettle = kSettle;
                    break;
                }
                case 2: {  // exit + extrude region depth 10
                    if (sk) sk->exitSketch(st, /*keep=*/true);
                    st.docMirror.resync(st.worker);
                    nlohmann::json region = {{"kind","region"},{"sketch",skFid},
                        {"centroid",nlohmann::json::array({50.0,20.0})},{"hint_index",0}};
                    auto r = applyOne({{"op","add_feature"},{"feature",{
                        {"type","extrude"},{"name","Boss-Extrude1"},
                        {"params",{{"depth",{{"value",10.0},{"expr",nullptr}}},{"end","blind"},{"mode","boss"}}},
                        {"refs",{{"profile",nlohmann::json::array({region})}}}}}});
                    if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
                    bool exok = false;
                    if (r.feature_status.is_array() && !r.feature_status.empty())
                        exok = r.feature_status.back().value("ok",false);
                    std::printf("sketch: exit + extrude region depth 10 ok=%d\n", (int)exok);
                    std::fflush(stdout);
                    sketchCapture = skSavePath + "/sketch_03_solid.png"; skSettle = kSettle;
                    break;
                }
                case 3: {  // mid-height sketch (z=5) + model refs resolved from the solid
                    auto r = applyOne({{"op","add_feature"},{"feature",{
                        {"type","sketch"},{"name","RelSketch"},
                        {"refs",{{"plane","plane.top"}}},
                        {"params",{{"offset",{{"value",5.0},{"expr",nullptr}}},
                                   {"entities",{
                                       {{"id","e1"},{"type","line"},{"p1",{10.0,46.0}},{"p2",{60.0,47.0}}},
                                       {{"id","e2"},{"type","point"},{"p",{92.0,35.0}}},
                                       {{"id","e3"},{"type","point"},{"p",{95.0,5.0}}}}},
                                   {"constraints",nlohmann::json::array()},
                                   {"auto_define",false}}}}}});
                    skRelFid = (r.id_map.is_object() && r.id_map.contains("$0")) ? r.id_map["$0"].get<std::string>() : "";
                    skRelLine = "e1"; skRelPierce = "e2"; skRelVertex = "e3";
                    // Classify the solid's topology (x 0..100, y 0..40, z 0..10) from resolved picks.
                    auto centroidOf = [](const nlohmann::json& o, double c[3]) {
                        if (!o.contains("centroid") || !o["centroid"].is_array() || o["centroid"].size() < 3) return false;
                        for (int k = 0; k < 3; ++k) c[k] = o["centroid"][k].get<double>();
                        return true;
                    };
                    for (uint32_t tid = 1; tid <= 24; ++tid) {
                        std::string se;
                        const std::string s = st.docMirror.resolvePick(st.worker, 1, "edge", tid, se);
                        auto o = nlohmann::json::parse(s, nullptr, false);
                        double c[3];
                        if (!o.is_object() || !centroidOf(o, c)) continue;
                        if (std::abs(c[2] - 10.0) < 1e-3 && std::abs(c[1] - 40.0) < 1e-3) { skTopEdgeSel = s; skTopEdgeTid = (int)tid; }
                        if (std::abs(c[2] - 5.0) < 1e-3 && std::abs(c[0] - 100.0) < 1e-3 && std::abs(c[1] - 40.0) < 1e-3) skVertEdgeSel = s;
                    }
                    for (uint32_t tid = 1; tid <= 16; ++tid) {
                        std::string se;
                        const std::string s = st.docMirror.resolvePick(st.worker, 1, "vertex", tid, se);
                        auto o = nlohmann::json::parse(s, nullptr, false);
                        double c[3];
                        if (!o.is_object() || !centroidOf(o, c)) continue;
                        if (std::abs(c[0] - 100.0) < 1e-3 && std::abs(c[1]) < 1e-3 && std::abs(c[2] - 10.0) < 1e-3) skVertexSel = s;
                    }
                    for (uint32_t tid = 1; tid <= 8; ++tid) {
                        std::string se;
                        const std::string s = st.docMirror.resolvePick(st.worker, 1, "face", tid, se);
                        auto o = nlohmann::json::parse(s, nullptr, false);
                        double c[3];
                        if (o.is_object() && centroidOf(o, c) && std::abs(c[2] - 10.0) < 1e-3) { skTopFaceSel = s; skTopFaceTid = (int)tid; }
                    }
                    if (sk && !skRelFid.empty()) sk->enterForFeature(st, skRelFid);
                    // Headless runs have no pointer: park it inside the viewport so the Add
                    // Relation popup (placed at the mouse) opens on screen in the next step.
                    if (ImVec2 lo, hi; ui::viewportClearRect(lo, hi))
                        ImGui::GetIO().AddMousePosEvent(lo.x + (hi.x - lo.x) * 0.35f,
                                                        lo.y + (hi.y - lo.y) * 0.30f);
                    std::printf("sketch: relation sketch %s; refs top_edge=%d vertical_edge=%d vertex=%d top_face=%d\n",
                                skRelFid.c_str(), (int)!skTopEdgeSel.empty(), (int)!skVertEdgeSel.empty(),
                                (int)!skVertexSel.empty(), (int)!skTopFaceSel.empty());
                    std::fflush(stdout);
                    skSettle = 30;   // let Normal-To finish before the popup capture
                    break;
                }
                case 4: {  // Add Relation popup over a sketch line + a selected model edge
                    st.selection.clear();
                    if (!skTopEdgeSel.empty()) {
                        core::SelItem it;
                        it.hit.body_id = 1; it.hit.kind = render::PickKind::Edge;
                        it.hit.topo_id = (uint32_t)skTopEdgeTid;
                        it.selector = skTopEdgeSel; it.pending_resolve = false;
                        st.selection.mutableItems().push_back(it);
                    }
                    if (sk) { sk->selectEntities({skRelLine}); sk->onRibbonCommand(st, "sk_relations"); }
                    std::printf("sketch: Add Relation popup opened for %s + model edge\n", skRelLine.c_str());
                    std::fflush(stdout);
                    skSettle = 3;   // auto-resized ImGui windows stay hidden on their first frame
                    break;
                }
                case 5: {  // capture the popup once it has a size
                    sketchCapture = skSavePath + "/sketch_04_relpopup.png"; skSettle = kSettle;
                    break;
                }
                case 6: {  // the popup's batches: collinear to the edge, pierce, vertex coincident
                    st.selection.clear();
                    // Refreshing the sketch below closes the popup. A queued Escape
                    // would be delivered to the refreshed sketch on the next frame.
                    auto batch = [&](const nlohmann::json& ref, const nlohmann::json& con) {
                        auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
                            {{"op","sketch_convert"},{"sketch",skRelFid},{"refs",nlohmann::json::array({ref})},
                             {"construction",true},{"fix",true},{"associative",true}},
                            {{"op","sketch_add_constraint"},{"sketch",skRelFid},{"constraint",con}}}));
                        if (!r.ok) std::printf("sketch: relation batch FAILED: %s\n", r.error_message.c_str());
                        return r.ok;
                    };
                    const auto topEdge = nlohmann::json::parse(skTopEdgeSel, nullptr, false);
                    const auto vertEdge = nlohmann::json::parse(skVertEdgeSel, nullptr, false);
                    const auto vertex = nlohmann::json::parse(skVertexSel, nullptr, false);
                    const bool okCol = batch({{"kind","edge"},{"selector",topEdge}},
                        {{"type","collinear"},{"refs",{skRelLine,"$0"}}});
                    const bool okPie = batch({{"kind","edge"},{"selector",vertEdge},{"mode","pierce"},{"near",{92.0,35.0}}},
                        {{"type","coincident"},{"refs",{skRelPierce + ".p","$0"}}});
                    const bool okVtx = batch({{"kind","vertex"},{"selector",vertex}},
                        {{"type","coincident"},{"refs",{skRelVertex + ".p","$0"}}});
                    nlohmann::json sres;
                    st.worker.call("sketch_solve", {{"doc_id",st.docMirror.docId()},{"sketch",skRelFid}}, sres, err);
                    auto ent = [&](const std::string& id) {
                        if (sres.contains("entities") && sres["entities"].is_array())
                            for (const auto& e : sres["entities"]) if (e.value("id",std::string()) == id) return e;
                        return nlohmann::json();
                    };
                    const auto L = ent(skRelLine), P = ent(skRelPierce), Q = ent(skRelVertex);
                    std::printf("sketch: model relations collinear=%d pierce=%d vertex=%d -> line y=(%.3f,%.3f) pierce=(%.3f,%.3f) vertex=(%.3f,%.3f) dof=%d\n",
                                (int)okCol, (int)okPie, (int)okVtx,
                                L.is_object() ? L["p1"][1].get<double>() : -1.0, L.is_object() ? L["p2"][1].get<double>() : -1.0,
                                P.is_object() ? P["p"][0].get<double>() : -1.0, P.is_object() ? P["p"][1].get<double>() : -1.0,
                                Q.is_object() ? Q["p"][0].get<double>() : -1.0, Q.is_object() ? Q["p"][1].get<double>() : -1.0,
                                sres.value("dof", -1));
                    std::fflush(stdout);
                    if (sk) sk->enterForFeature(st, skRelFid);
                    skSettle = 30;
                    break;
                }
                case 7: {  // Fully Define + Display/Delete Relations panel
                    if (sk) {
                        sk->clearEntitySelection();
                        sk->onRibbonCommand(st, "sk_fully_define");
                        sk->onRibbonCommand(st, "sk_display_relations");
                    }
                    std::printf("sketch: fully define -> %s\n", sk ? sk->statusLine().c_str() : "?");
                    std::fflush(stdout);
                    sketchCapture = skSavePath + "/sketch_05_relations.png"; skSettle = kSettle;
                    break;
                }
                case 8: {  // Convert Entities of the solid's top face (one batched op), timed
                    if (sk) sk->onRibbonCommand(st, "sk_display_relations");
                    st.selection.clear();
                    if (!skTopFaceSel.empty()) {
                        core::SelItem it;
                        it.hit.body_id = 1; it.hit.kind = render::PickKind::Face;
                        it.hit.topo_id = (uint32_t)skTopFaceTid;
                        it.selector = skTopFaceSel; it.pending_resolve = false;
                        st.selection.mutableItems().push_back(it);
                    }
                    const auto t0 = std::chrono::steady_clock::now();
                    if (sk) sk->onRibbonCommand(st, "sk_convert_ent");
                    const double ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
                    std::printf("sketch: convert top face %.1f ms -> %s\n", ms,
                                sk ? sk->statusLine().c_str() : "?");
                    std::fflush(stdout);
                    sketchCapture = skSavePath + "/sketch_06_convert.png"; skSettle = kSettle;
                    break;
                }
                default:
                    if (sk) sk->exitSketch(st, /*keep=*/true);
                    st.sketchShotDone = true;
                    std::printf("sketch: scenario complete\n"); std::fflush(stdout);
                    break;
            }
            if (skStep <= 8) ++skStep;
        }
    }

    // ---------- 3D sketch scenario (CHUDWARE_SHOT=sketch3d) ----------
    // new part -> add a sketch3d feature (Z-axis line chained into a 3-pt arc; fix + along_axis
    // + coincident constraints) -> enter the 3D sketcher (overlay + toolbar + working-plane grid)
    // -> screenshot -> constrained drag of the arc end via sketch3d_drag + edit_feature commit
    // -> screenshot. Same per-step backbuffer capture mechanism as the 2D sketch scenario.
    if (st.wantSketch3d && st.workerStarted && !st.sketch3dShotDone && st.frame >= 5) {
        if (!s3DirReady) {
            s3DirReady = true;
            const char* repo = std::getenv("CHUDWARE_REPO");
            std::string base = repo ? std::string(repo) : std::string(".");
            s3SavePath = base + "/scratch/sketch3d_shots";
            std::error_code ec; std::filesystem::create_directories(s3SavePath, ec);
        }
        const int kSettle = 4;
        if (s3Settle > 0) { --s3Settle; }
        else if (s3Capture.empty()) {
            std::string err;
            switch (s3Step) {
                case 0: {  // new part + sketch3d (line + 3-pt arc, constrained) + enter
                    if (!st.docMirror.newPart(st.worker, err)) {
                        std::printf("sketch3d: new_part FAILED: %s\n", err.c_str()); std::fflush(stdout);
                        st.sketch3dShotDone = true; break;
                    }
                    nlohmann::json s3op = nlohmann::json::parse(R"JSON(
                        {"op":"add_feature","feature":{"type":"sketch3d","name":"3DSketch1",
                         "params":{
                           "entities":[
                             {"id":"e1","type":"line","construction":false,
                              "p1":[0,0,0],"p2":[0,0,60]},
                             {"id":"e2","type":"arc","construction":false,
                              "p1":[0,0,60],"pm":[2.93,0,67.07],"p2":[10,0,70]}],
                           "constraints":[
                             {"id":"c1","type":"fix","refs":["e1.p1"]},
                             {"id":"c2","type":"along_axis","refs":["e1"],"axis":"z"},
                             {"id":"c3","type":"coincident","refs":["e1.p2","e2.p1"]}]}}}
                    )JSON");
                    auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({s3op}));
                    s3Fid = (r.ok && r.id_map.is_object() && r.id_map.contains("$0"))
                                ? r.id_map["$0"].get<std::string>() : std::string("f1");
                    bool entered = st.sketch3dMode && st.sketch3dMode->enterForFeature(st, s3Fid);
                    st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
                    st.pan[0] = st.pan[1] = st.pan[2] = 0.0f;
                    std::printf("sketch3d: feature %s (line+arc) entered=%d ok=%d status=%s\n",
                                s3Fid.c_str(), (int)entered, (int)r.ok,
                                st.sketch3dMode ? st.sketch3dMode->statusLine().c_str() : "?");
                    std::fflush(stdout);
                    s3Capture = s3SavePath + "/sketch3d_01_enter.png"; s3Settle = kSettle;
                    break;
                }
                case 1: {  // constrained drag of the arc end (transient) + edit_feature commit
                    nlohmann::json dres;
                    nlohmann::json dragP = {{"doc_id",st.docMirror.docId()},{"sketch",s3Fid},
                        {"handle","e2.p2"},{"xyz",nlohmann::json::array({18.0,6.0,72.0})}};
                    bool dok = st.worker.call("sketch3d_drag", dragP, dres, err) &&
                               dres.value("ok", false);
                    if (dok && dres.contains("entities")) {
                        st.docMirror.applyOps(st.worker, nlohmann::json::array({
                            {{"op","edit_feature"},{"id",s3Fid},
                             {"params",{{"entities",dres["entities"]}}}}}));
                    }
                    // re-enter refreshes the overlay from the committed doc
                    if (st.sketch3dMode) st.sketch3dMode->enterForFeature(st, s3Fid);
                    std::printf("sketch3d: drag e2.p2 ok=%d converged=%d; committed; status=%s\n",
                                (int)dok, (int)dres.value("converged", false),
                                st.sketch3dMode ? st.sketch3dMode->statusLine().c_str() : "?");
                    std::fflush(stdout);
                    s3Capture = s3SavePath + "/sketch3d_02_drag.png"; s3Settle = kSettle;
                    break;
                }
                default:
                    if (st.sketch3dMode) st.sketch3dMode->exitSketch(st, /*keep=*/true);
                    st.sketch3dShotDone = true;
                    std::printf("sketch3d: scenario complete\n"); std::fflush(stdout);
                    break;
            }
            if (s3Step <= 1) ++s3Step;
        }
    }

    // ---------- C20b assembly scenario (CHUDWARE_SHOT=asm) ----------
    // Mirrors engine/doc/test_worker_asm.py through the C++ DocMirror/AsmPanels stack:
    //   author + save base.step+ (40x40x10 plate, 8mm hole) and peg.step+ (r=3.9, h=20),
    //   new assembly, insert both, concentric (hole<->peg) + coincident ANTI (plate top<->peg
    //   bottom) -> peg seats at (0,0,15); screenshot the seated assembly with the Mates folder
    //   visible; explode factor 1.0 -> screenshot; interference window open -> screenshot; then
    //   suppress / unsuppress / delete mates by clicking their tree row buttons, ending mate-free.
    // Per-step captures reuse the m1/sketch backbuffer-write mechanism (asmCapture).
    if (st.wantAsm && st.workerStarted && !st.asmShotDone && st.frame >= 5) {
        auto* ap = st.asmPanels;
        if (!asmDirReady) {
            asmDirReady = true;
            const char* repo = std::getenv("CHUDWARE_REPO");
            std::string base = repo ? std::string(repo) : std::string(".");
            asmSavePath = base + "/scratch/asm_shots";
            asmBasePath = asmSavePath + "/base.step+";
            asmPegPath  = asmSavePath + "/peg.step+";
            std::error_code ec; std::filesystem::create_directories(asmSavePath, ec);  // W1-B (item 12)
        }
        // Helper: author a part via raw worker calls (doc_new part -> apply_ops -> save -> close).
        auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
        auto makePart = [&](const std::string& name, const nlohmann::json& ops,
                            const std::string& path) -> bool {
            nlohmann::json res; std::string err;
            if (!st.worker.call("doc_new", {{"kind", "part"}, {"name", name}}, res, err)) return false;
            std::string did = res.value("doc_id", std::string());
            int rev = res.value("revision", 0);
            nlohmann::json ap2;
            if (!st.worker.call("doc_apply_ops",
                    {{"doc_id", did}, {"base_revision", rev}, {"ops", ops}}, ap2, err)) return false;
            nlohmann::json sv;
            if (!st.worker.call("doc_save", {{"doc_id", did}, {"path", path}}, sv, err)) return false;
            nlohmann::json cl;
            st.worker.call("doc_close", {{"doc_id", did}}, cl, err);
            return true;
        };
        const int kSettle = 4;
        if (asmSettle > 0) { --asmSettle; }
        else if (asmCapture.empty()) switch (asmStep) {  // only advance when no capture pending
            case 0: {  // author the two parts
                nlohmann::json baseOps = nlohmann::json::array();
                baseOps.push_back({{"op","add_feature"},{"feature",{
                    {"type","box"},{"name","Plate"},{"suppressed",false},
                    {"params",{{"length",dim(40)},{"width",dim(40)},{"height",dim(10)},
                               {"centered",true}}},{"refs",nlohmann::json::object()}}}});
                baseOps.push_back({{"op","add_feature"},{"feature",{
                    {"type","cylinder"},{"name","Hole"},{"suppressed",false},
                    {"params",{{"radius",dim(4)},{"height",dim(12)},{"centered",true},
                               {"mode","cut"}}},{"refs",nlohmann::json::object()}}}});
                nlohmann::json pegOps = nlohmann::json::array();
                pegOps.push_back({{"op","add_feature"},{"feature",{
                    {"type","cylinder"},{"name","Peg"},{"suppressed",false},
                    {"params",{{"radius",dim(3.9)},{"height",dim(20)},{"centered",true}}},
                    {"refs",nlohmann::json::object()}}}});
                bool okB = makePart("base", baseOps, asmBasePath);
                bool okP = makePart("peg", pegOps, asmPegPath);
                std::printf("asm: parts authored base=%d peg=%d\n", (int)okB, (int)okP);
                std::fflush(stdout);
                asmSettle = 2; ++asmStep; break;
            }
            case 1: {  // new assembly (inserts follow in case 2)
                std::string err;
                if (!st.docMirror.newAssembly(st.worker, err)) {
                    std::printf("asm: new_assembly FAILED: %s\n", err.c_str()); std::fflush(stdout);
                    st.asmShotDone = true; break;
                }
                asmDoc = st.docMirror.docId();
                st.yaw = 28; st.pitch = 22; st.zoom = 1.0f;
                ++asmStep; break;
            }
            case 2: {  // insert base, then peg (offset away from the hole), then resolve k2
                // insertComponent is applyOpsAsync against the current base revision, so the
                // peg is submitted only after the base insert completed.
                if (asmInsertsFailed == 0 && asmInsertsSubmitted == asmInsertsDone &&
                    asmInsertsSubmitted < 2) {
                    int* done = &asmInsertsDone;
                    int* failed = &asmInsertsFailed;
                    auto onInserted = [done, failed](ui::AsmPanels::InsertOutcome outcome,
                                                     const std::string& error) {
                        ++*done;
                        if (outcome != ui::AsmPanels::InsertOutcome::Success) {
                            ++*failed;
                            std::printf(outcome == ui::AsmPanels::InsertOutcome::Superseded
                                            ? "asm: insert superseded: %s\n" : "asm: insert FAILED: %s\n",
                                        error.c_str());
                            std::fflush(stdout);
                        }
                    };
                    std::string aicm;
                    if (asmInsertsSubmitted == 0) {
                        ap->insertComponent(st, asmBasePath, nullptr, aicm, onInserted);
                    } else {
                        nlohmann::json off = nlohmann::json::array({1,0,0,30, 0,1,0,25, 0,0,1,18, 0,0,0,1});
                        ap->insertComponent(st, asmPegPath, off, aicm, onInserted);
                    }
                    ++asmInsertsSubmitted;
                    break;
                }
                const auto& tr = st.docMirror.tree();
                const bool landed = asmInsertsDone >= 2 && st.rebuildsInFlight == 0 &&
                                    tr.contains("components") && tr["components"].is_array() &&
                                    tr["components"].size() >= 2;
                if (!landed && asmInsertsFailed == 0 && ++asmInsertWaitFrames < 3600) break;
                if (landed) asmK2 = tr["components"][1].value("id", std::string());
                std::printf("asm: assembly %s inserted base+peg (peg=%s)\n",
                            asmDoc.c_str(), asmK2.c_str());
                std::fflush(stdout);
                asmSettle = kSettle; ++asmStep; break;
            }
            case 3: {  // concentric + coincident(anti) mates -> peg seats at z=15
                // Resolve the mate selectors via the asm pick path (component-body ordinals).
                auto resolveAsm = [&](int bodyId, const char* kind, int topo,
                                      std::string& comp) -> nlohmann::json {
                    std::string err;
                    std::string s = st.docMirror.resolvePickAsm(st.worker, bodyId, kind, topo, comp, err);
                    if (s.empty()) return nlohmann::json();
                    try { return nlohmann::json::parse(s); } catch (...) { return nlohmann::json(); }
                };
                // Scan base (body 1) faces for the hole cylinder + the top plane (max z plane).
                std::string cBase, cPeg;
                nlohmann::json holeCyl, topPlate;
                for (int t = 1; t <= 30; ++t) {
                    std::string comp;
                    nlohmann::json s = resolveAsm(1, "face", t, comp);
                    if (!s.is_object()) break;
                    cBase = comp;
                    std::string surf = s.value("surf", std::string());
                    if (surf == "cylinder" && holeCyl.is_null()) holeCyl = s;
                    if (surf == "plane") {
                        double z = s.contains("centroid") ? s["centroid"][2].get<double>() : -1e9;
                        double bz = topPlate.is_object() && topPlate.contains("centroid")
                                    ? topPlate["centroid"][2].get<double>() : -1e9;
                        if (z > bz) topPlate = s;
                    }
                }
                // Scan peg (body 2) faces for its cylinder + the bottom plane (min z plane).
                nlohmann::json pegCyl, botPeg;
                for (int t = 1; t <= 30; ++t) {
                    std::string comp;
                    nlohmann::json s = resolveAsm(2, "face", t, comp);
                    if (!s.is_object()) break;
                    cPeg = comp;
                    std::string surf = s.value("surf", std::string());
                    if (surf == "cylinder" && pegCyl.is_null()) pegCyl = s;
                    if (surf == "plane") {
                        double z = s.contains("centroid") ? s["centroid"][2].get<double>() : 1e9;
                        double bz = botPeg.is_object() && botPeg.contains("centroid")
                                    ? botPeg["centroid"][2].get<double>() : 1e9;
                        if (z < bz) botPeg = s;
                    }
                }
                std::string aicm;
                if (holeCyl.is_object() && pegCyl.is_object()) {
                    nlohmann::json refs = nlohmann::json::array();
                    refs.push_back({{"component", cBase}, {"selector", holeCyl}});
                    refs.push_back({{"component", cPeg},  {"selector", pegCyl}});
                    ap->addMate(st, "concentric", "aligned", refs, aicm);
                }
                if (topPlate.is_object() && botPeg.is_object()) {
                    nlohmann::json refs = nlohmann::json::array();
                    refs.push_back({{"component", cBase}, {"selector", topPlate}});
                    refs.push_back({{"component", cPeg},  {"selector", botPeg}});
                    ap->addMate(st, "coincident", "anti", refs, aicm);
                }
                // Read the solved peg transform z from the tree.
                asmSolvedZ = -999.0;
                const auto& tr = st.docMirror.tree();
                if (tr.contains("components"))
                    for (const auto& c : tr["components"])
                        if (c.value("id", std::string()) == asmK2 &&
                            c.contains("transform") && c["transform"].is_array() &&
                            c["transform"].size() == 16)
                            asmSolvedZ = c["transform"][11].get<double>();
                // Open the Mate form so the screenshot shows the assembly Mate PM; the Mates
                // folder itself lives in the FeatureManager tree (visible alongside). Close the
                // auto-opened Insert window so the tree's Mates folder is unobscured.
                ap->closeInsert();
                ap->openMateForm();
                std::printf("asm: mates added; solved peg z=%.3f (expect 15)\n", asmSolvedZ);
                std::fflush(stdout);
                if (std::fabs(asmSolvedZ - 15.0) < 0.5)
                    std::printf("asm: PASS |z-15|<0.5\n");
                else
                    std::printf("asm: FAIL z=%.3f not within 0.5 of 15\n", asmSolvedZ);
                std::fflush(stdout);
                asmCapture = asmSavePath + "/asm_01_seated.png"; asmSettle = kSettle; ++asmStep; break;
            }
            case 4: {  // explode factor 1.0
                ap->closeMateForm();
                // Define an explode step for the peg (lift it +Z 40mm) so the slider has
                // something to act on, then activate the exploded view at factor 1.0.
                {
                    nlohmann::json step = {{"component", asmK2},
                        {"vector", nlohmann::json::array({0, 0, 1})}, {"distance", 40.0}};
                    nlohmann::json steps = nlohmann::json::array(); steps.push_back(step);
                    st.docMirror.applyOps(st.worker, nlohmann::json::array({
                        {{"op","asm_set_explode"},{"steps",steps}}}));
                }
                ap->handleCommand(st, "asm_explode");  // opens the Exploded View slider window
                ap->setExplode(st, true, 1.0f);
                std::printf("asm: explode factor=1.0 (peg +40mm)\n"); std::fflush(stdout);
                asmCapture = asmSavePath + "/asm_02_explode.png"; asmSettle = kSettle; ++asmStep; break;
            }
            case 5: {  // interference window
                ap->setExplode(st, false, 0.0f);  // collapse before checking real fit
                ap->closeExplode();               // dismiss the explode window so it isn't on top
                ap->openInterference(st);
                std::printf("asm: interference window open\n"); std::fflush(stdout);
                asmCapture = asmSavePath + "/asm_03_interference.png"; asmSettle = kSettle; ++asmStep; break;
            }
            // Mates section of the tree, driven by real clicks on the row buttons.
            case 6: {
                ap->closeAllToolForms(st);
                st.leftPaneTab = AppState::LP_FeatureManager;
                asmCapture = asmSavePath + "/asm_04_mates.png"; asmSettle = kSettle; ++asmStep; break;
            }
            case 7: case 9: case 11: case 13: {  // suppress, unsuppress, delete, delete the last
                if (st.rpc.busy() || st.rebuildsInFlight > 0) break;
                static SceneShotInput mateClick;
                const auto& tr = st.docMirror.tree();
                ImVec2 p;
                // Aim only as the click starts: a delete can land before its release frames end.
                if (mateClick.phase == 0 &&
                    (!tr.contains("mates") || tr["mates"].empty() ||
                     !ui::featureTreeMateActionPoint(tr["mates"][0].value("id", std::string()),
                                                     asmStep >= 11, p))) {
                    std::printf("asm: FAIL mate row button not drawn (step %d)\n", asmStep);
                    std::fflush(stdout);
                    st.asmShotDone = true; break;
                }
                if (!mateClick.click(p)) break;
                asmSettle = kSettle; ++asmStep; break;
            }
            case 8: case 10: case 12: case 14: {
                if (st.rpc.busy() || st.rebuildsInFlight > 0) break;
                const auto& mates = st.docMirror.tree()["mates"];
                const size_t count = mates.size();
                const bool first = count > 0 && mates[0].value("suppressed", false);
                const bool ok = asmStep == 8  ? count == 2 && first
                              : asmStep == 10 ? count == 2 && !first
                              : asmStep == 12 ? count == 1 : count == 0;
                static const char* names[] = {"05_mate_suppressed", "06_mate_unsuppressed",
                                              "07_mate_deleted", "08_no_mates"};
                const char* name = names[(asmStep - 8) / 2];
                std::printf("asm: %s %s (mates=%zu, first suppressed=%d)\n", ok ? "PASS" : "FAIL",
                            name, count, (int)first);
                std::fflush(stdout);
                asmCapture = asmSavePath + "/asm_" + name + ".png";
                asmSettle = kSettle; ++asmStep; break;
            }
            default:
                st.asmShotDone = true;
                std::printf("asm: scenario complete (solved z=%.3f)\n", asmSolvedZ);
                std::fflush(stdout);
                break;
        }
    }

    // ---------- C19 FEA scenario (CHUDWARE_SHOT=fea) ----------
    // new part -> box 60x40x10 -> static study: fix the -X end face, the default 100 N -Z force on
    // the +X end, steel 1018, mesh density 0.2 -> run -> von Mises colormap. Same frame gate and
    // idle waits as simaudit's static states (newStudy / run refuse while an engine RPC is in
    // flight, which is how the old frame-0 sequence silently ended with no study). Prints
    // "fea: PASS ..." or "fea: FAILED [code] ..." and exits non-zero on failure.
    // CHUDWARE_FEA_ORDER=1 chooses linear elements first; CHUDWARE_FEA_PAGE=mesh|run|results|quadratic stops
    // on that page without a run, quadratic after a click on "Use quadratic elements" there; CHUDWARE_FEA_SAVE=<new .step+ path> saves the solved part.
    if (st.wantFea && st.workerStarted && !st.feaShotDone && st.frame >= 5) {
        StudyShot& F = g_feaShot;
        constexpr float kDensity = 0.2f;
        constexpr double kReadyTimeoutS = 30.0;
        const double kRunTimeoutS = std::getenv("CHUDWARE_SHOT_DOC") ? 600.0 : 30.0;
        const double kResultTimeoutS = std::getenv("CHUDWARE_SHOT_DOC") ? 1200.0 : 90.0;  // real parts solve longer
        if (st.simManager) st.simManager->tick(st);  // pump so completion lands while we wait
        if (feaSettle > 0) { --feaSettle; }
        else switch (feaStep) {
            case 60: {  // the setup is ready: choose the elements, open the asked page or run
                if (!studyShotReady(st, F, "fea", kReadyTimeoutS)) {
                    if (F.failed) feaStep = 99;
                    break;
                }
                ui::SimManager& sm = *st.simManager;
                const char* order = std::getenv("CHUDWARE_FEA_ORDER");
                nlohmann::json study = sm.activeStudyDefinition();
                if (order && study.value("mesh_order", 2) != std::atoi(order)) {
                    study["mesh_order"] = std::atoi(order);
                    std::string error;
                    if (!sm.configureActiveStudy(st, study, error) &&
                        pipingNow() - F.stepStart > kReadyTimeoutS) {
                        studyShotFail(F, "fea", "order", error);
                        feaStep = 99;
                    }
                    break;
                }
                const char* page = std::getenv("CHUDWARE_FEA_PAGE");
                F.stepStart = pipingNow();
                F.lastTry = 0.0;
                feaSettle = page ? 30 : 2;
                if (page) sm.handleCommand(st, std::strcmp(page, "run") == 0 || std::strcmp(page, "results") == 0
                                                         ? "sim_results" : "sim_mesh");
                feaStep = !page ? 2 : std::strcmp(page, "run") == 0 || std::strcmp(page, "quadratic") == 0 ? 62 : 99;
                break;
            }
            case 62: case 63: case 64: {  // click the second of the panel's steps (Run) or the button
                static ImVec2 target;
                const bool run = std::strcmp(std::getenv("CHUDWARE_FEA_PAGE"), "run") == 0;
                const char* label = run ? "##step" : "Use quadratic elements";
                auto& io = ImGui::GetIO();
                if (feaStep == 62) {
                    target = ImVec2(0.0f, 0.0f);
                    int skip = run ? 1 : 0;
                    for (const auto& item : ui::audit::observedItems())
                        if (shotLabel(item, label) && skip-- == 0) target = shotPoint(item);
                    if (target.y == 0.0f) {
                        if (pipingNow() - F.stepStart <= kReadyTimeoutS) break;
                        studyShotFail(F, "fea", "page", std::string("no \"") + label + "\" in the panel");
                        feaStep = 99; break;
                    }
                }
                io.AddMousePosEvent(target.x, target.y);
                if (feaStep != 62) io.AddMouseButtonEvent(0, feaStep == 63);
                feaSettle = feaStep == 64 ? 20 : 1;
                feaStep = feaStep == 64 ? 99 : feaStep + 1; break;
            }
            case 61: {  // keep the solved part once its result line is saved
                if (st.rpc.busy() || st.rpc.interactionBusy()) break;
                std::string error;
                if (!st.docMirror.save(st.worker, std::getenv("CHUDWARE_FEA_SAVE"), error))
                    studyShotFail(F, "fea", "save", error);
                feaStep = 99; break;
            }
            case 0: {  // New part + box, or $CHUDWARE_SHOT_DOC's own saved static study
                F.t0 = pipingNow();
                if (const char* doc = std::getenv("CHUDWARE_SHOT_DOC"); doc && *doc) {
                    st.requestOpenPath = doc;
                    std::printf("fea: opening %s\n", doc);
                    std::fflush(stdout);
                    F.stepStart = pipingNow();
                    feaStep = 50; break;
                }
                int rev = 0;
                const std::string why = studyShotBox(st, F, "Box1", 60.0, 40.0, 10.0, rev);
                if (!why.empty()) { studyShotFail(F, "fea", "box", why); feaStep = 99; break; }
                std::printf("fea: box 60x40x10 mm doc=%s rev=%d\n", F.docId.c_str(), rev);
                std::fflush(stdout);
                st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
                F.stepStart = pipingNow();
                feaSettle = 3; ++feaStep; break;
            }
            case 1: {  // Static study + resolved fixture/load faces (-X end / +X end)
                if (!studyShotReady(st, F, "fea", kReadyTimeoutS)) {
                    if (F.failed) feaStep = 99;
                    break;
                }
                ui::SimManager& sm = *st.simManager;
                st.activeWorkspace = AppState::Workspace::Simulate;
                st.leftPaneTab = AppState::LP_Simulation;
                st.showRibbon = true;
                st.showSimulationTools = true;
                st.ribbonTab = kSaTabStatic;
                F.studyBefore = sm.studyCount();
                sm.handleCommand(st, "sim_new_static");
                F.stepStart = pipingNow();
                feaStep = 101; break;
            }
            case 101: {
                if (!studyShotReady(st, F, "fea", kReadyTimeoutS)) {
                    if (F.failed) feaStep = 99;
                    break;
                }
                ui::SimManager& sm = *st.simManager;
                if (sm.studyCount() != F.studyBefore + 1) {
                    studyShotFail(F, "fea", "study_not_created",
                                  "sim_new_static added no study (status: " + st.status + ")");
                    feaStep = 99; break;
                }
                sm.configureActive(st, kDensity, "steel_1018");
                F.stepStart = pipingNow();
                feaStep = 102; break;
            }
            case 102: {  // The material edits the part, so the study list reloads before the picks
                if (!studyShotReady(st, F, "fea", kReadyTimeoutS)) {
                    if (F.failed) feaStep = 99;
                    break;
                }
                ui::SimManager& sm = *st.simManager;
                // -X / +X end faces by centroid, injected exactly as a viewport click resolves them.
                struct Face { uint32_t tid = 0; nlohmann::json sel; double cx = 0.0; };
                Face lo, hi;
                lo.cx = 1e30; hi.cx = -1e30;
                for (uint32_t tid = 1; tid <= 12; ++tid) {
                    std::string se;
                    const std::string s = st.docMirror.resolvePick(st.worker, 1, "face", tid, se);
                    if (s.empty()) continue;
                    nlohmann::json o = nlohmann::json::parse(s, nullptr, false);
                    if (!o.is_object() || !o.contains("centroid") || !o["centroid"].is_array() ||
                        o["centroid"].empty())
                        continue;
                    const double cx = o["centroid"][0].get<double>();
                    if (cx < lo.cx) lo = {tid, o, cx};
                    if (cx > hi.cx) hi = {tid, o, cx};
                }
                if (lo.tid == 0 || hi.tid == 0 || lo.tid == hi.tid) {
                    studyShotFail(F, "fea", "faces", "the box end faces did not resolve");
                    feaStep = 99; break;
                }
                auto pick = [&](const Face& f, const char* cmd) {
                    st.selection.clear();
                    core::SelItem it;
                    it.hit.body_id = 1;
                    it.hit.kind = render::PickKind::Face;
                    it.hit.topo_id = f.tid;
                    it.selector = f.sel.dump();
                    it.pending_resolve = false;
                    st.selection.mutableItems().push_back(it);
                    sm.handleCommand(st, cmd);
                    st.ribbonTab = kSaTabStatic;
                };
                pick(lo, "sim_fixture");
                pick(hi, "sim_load_force");
                st.selection.clear();
                std::printf("fea: static study, steel 1018, density %.1f, fixture x=%.1f, force x=%.1f\n",
                            kDensity, lo.cx, hi.cx);
                std::fflush(stdout);
                F.stepStart = pipingNow();
                F.lastTry = 0.0;
                feaSettle = 2; feaStep = 60; break;
            }
            case 50: {  // saved doc: opened, meshed, and its studies listed in the Simulate workspace
                if (pipingNow() - F.stepStart > 300.0) {
                    studyShotFail(F, "fea", "open", "the document or its saved studies did not load");
                    feaStep = 99; break;
                }
                if (!st.docMirror.hasDoc() || !st.hasDocMesh || st.rpc.busy() || !st.simManager) break;
                F.docId = st.docMirror.docId();
                st.activeWorkspace = AppState::Workspace::Simulate;
                st.leftPaneTab = AppState::LP_Simulation;
                st.showRibbon = true;
                st.showSimulationTools = true;
                st.ribbonTab = kSaTabStatic;
                ui::SimManager& sm = *st.simManager;
                if (sm.studyCount() == 0) break;
                if (sm.activeStudyId().empty()) {
                    const char* id = std::getenv("CHUDWARE_SHOT_STUDY");
                    if (!id || !sm.selectStudyById(st, id)) {
                        studyShotFail(F, "fea", "study", "set CHUDWARE_SHOT_STUDY to a saved study id");
                        feaStep = 99; break;
                    }
                }
                st.yaw = 35; st.pitch = 28;
                std::printf("fea: saved study %s on doc=%s\n", sm.activeStudyId().c_str(), F.docId.c_str());
                std::fflush(stdout);
                F.stepStart = pipingNow();
                F.lastTry = 0.0;
                feaSettle = 10; feaStep = 60; break;
            }
            case 2: {  // Run (retried while the engine finishes the setup saves)
                if (st.docMirror.docId() != F.docId || !st.simManager) {
                    studyShotFail(F, "fea", "doc_switched", "the scenario's part is no longer active");
                    feaStep = 99; break;
                }
                ui::SimManager& sm = *st.simManager;
                if (!studyShotRun(st, F, "fea", kRunTimeoutS,
                                  [&] { return sm.runUi().running || st.colormapOn; })) {
                    if (F.failed) feaStep = 99;
                    break;
                }
                std::printf("fea: run started (%.1f s after start)\n", pipingNow() - F.t0);
                std::fflush(stdout);
                F.stepStart = pipingNow();
                F.idleSince = 0.0;
                ++feaStep; break;
            }
            case 3: {  // Wait for the von Mises colormap (the result lands on the Results node)
                const double now = pipingNow();
                if (st.colormapOn) {
                    std::printf("fea: PASS colormap=1 legend=%d solve=%.1f s total=%.1f s\n",
                                (int)st.legendOn, now - F.stepStart, now - F.t0);
                    std::fflush(stdout);
                    feaSettle = 8;  // let the legend + overlay settle before the capture
                    F.stepStart = now;
                    feaStep = std::getenv("CHUDWARE_FEA_PROBE") ? 4 : std::getenv("CHUDWARE_FEA_SAVE") ? 61 : 99;
                    break;
                }
                const bool running = st.simManager && st.simManager->runUi().running;
                if (running) {
                    F.idleSince = 0.0;
                } else if (F.idleSince == 0.0) {
                    F.idleSince = now;  // finished: open Results like "View results" does
                    if (st.simManager) st.simManager->handleCommand(st, "sim_results");
                } else if (now - F.idleSince > 10.0) {
                    studyShotFail(F, "fea", "no_result",
                                  "the run ended without a result colormap (status: " + st.status + ")");
                    feaStep = 99; break;
                }
                if (now - F.stepStart > kResultTimeoutS) {
                    studyShotFail(F, "fea", "timeout",
                                  "no result colormap within " + std::to_string((int)kResultTimeoutS) +
                                      " s (status: " + st.status + ")");
                    feaStep = 99;
                }
                break;
            }
            // CHUDWARE_FEA_PROBE=1: drive the actual probe button and three viewport
            // clicks. Optional CHUDWARE_FEA_REPORT is a fresh HTML output path.
            case 4: case 5: case 6: case 7: case 8: case 9: {
                static ImVec2 target;
                static int phase = 0;
                auto &io = ImGui::GetIO();
                const char *report = std::getenv("CHUDWARE_FEA_REPORT");
                auto fail = [&](const std::string &message) {
                    io.AddMouseButtonEvent(0, false);
                    studyShotFail(F, "fea", "probe", message);
                    feaStep = 99;
                };
                if (pipingNow() - F.stepStart > 45.0) {
                    fail("timed out at step " + std::to_string(feaStep));
                    break;
                }
                if (feaStep == 9) {
                    std::ifstream file(std::filesystem::u8path(report), std::ios::binary);
                    if (!file) break;
                    const std::string html((std::istreambuf_iterator<char>(file)), {});
                    if (html.find("Surface samples") == std::string::npos ||
                        html.find("von Mises stress") == std::string::npos) {
                        fail("the report did not contain the probe series");
                        break;
                    }
                    std::printf("fea: probe report PASS\n");
                    feaStep = 99;
                    break;
                }
                if (phase == 0) {
                    if (feaStep == 4 || feaStep == 8) {
                        if (feaStep == 8) {
                            if (!shotItem("Surface samples", false)) {
                                fail("no surface graph after three clicks");
                                break;
                            }
                            std::printf("fea: surface probe graph PASS\n");
                            if (!report || !*report) { feaStep = 99; break; }
                            std::error_code ec;
                            const auto file = std::filesystem::u8path(report);
                            if (file.extension() != ".html" || std::filesystem::exists(file, ec) || ec) {
                                fail("use a new .html output path");
                                break;
                            }
                        }
                        const char *button = feaStep == 4 ? "Probe surface" : "Export report...";
                        const auto *item = shotItem(button);
                        if (!item) { shotScrollTo(button); break; }
                        target = shotPoint(*item);
                    } else {
                        if (!st.simManager->probingResult()) { fail("probe did not arm"); break; }
                        const auto center = st.renderer->modelCenter();
                        const float p[] = {center.x + (feaStep - 6) * 16.0f, center.y, center.z};
                        if (!sceneShotPoint(st, p, target)) { fail("sample outside viewport"); break; }
                    }
                }
                io.AddMousePosEvent(target.x, target.y);
                if (phase == 1) io.AddMouseButtonEvent(0, true);
                if (phase == 2) {
                    io.AddMouseButtonEvent(0, false);
                    ++feaStep;
                    feaSettle = 3;
                }
                phase = (phase + 1) % 3;
                break;
            }
            default:
                st.feaShotDone = true;
                std::printf("fea: scenario complete (%s)\n", F.failed ? "FAILED" : "PASS");
                std::fflush(stdout);
                break;
        }
    }

    // ---------- Disclosure-matrix scenario (CHUDWARE_SHOT=simdisc_mech|simdisc_ecad) ----------
    // Proves the Simulate tab's progressive disclosure: mech-only -> no electronics study
    // kinds in the "+ New Study" picker; with a PCB tab open -> electronics simulation +
    // firmware emulation rows appear. The picker is held open for the capture via the
    // SimManager's scripted-shot hook.
    if (st.wantSimDisc && st.workerStarted && !st.simDiscShotDone) {
        if (st.simManager) st.simManager->tick(st);
        if (sdSettle > 0) { --sdSettle; }
        else switch (sdStep) {
            case 0: {  // (ecad variant) open a PCB tab first so the disclosure scan sees it
                if (st.simDiscKind == 1) {
                    nlohmann::json res; std::string err;
                    if (st.worker.call("ecad_new", {{"kind", "pcb"}}, res, err, 20000) &&
                        !res.contains("code")) {
                        st.addEcadTab("pcb", res.value("doc_id", std::string()),
                                      res.value("revision", 0), "PCB1");
                        std::printf("simdisc: PCB tab opened (%s)\n",
                                    res.value("doc_id", std::string()).c_str());
                    } else {
                        std::printf("simdisc: ecad_new failed: %s\n", err.c_str());
                    }
                    std::fflush(stdout);
                }
                sdSettle = 3; ++sdStep; break;
            }
            case 1: {  // new part + box so the mechanical kinds are unlocked
                std::string err;
                st.docMirror.newPart(st.worker, err);
                nlohmann::json ops = nlohmann::json::array();
                ops.push_back({{"op","add_feature"},{"feature",{
                    {"type","box"},{"name","Box1"},{"params",{
                        {"length",{{"value",60.0},{"expr",nullptr}}},
                        {"width", {{"value",40.0},{"expr",nullptr}}},
                        {"height",{{"value",10.0},{"expr",nullptr}}}},
                    },{"centered",true}}}});
                auto r = st.docMirror.applyOps(st.worker, ops);
                if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
                std::printf("simdisc: part+box ok=%d\n", (int)r.ok);
                std::fflush(stdout);
                sdSettle = 6; ++sdStep; break;
            }
            case 2: {  // Simulate workspace + hold the study picker open for the capture
                st.activeWorkspace = AppState::Workspace::Simulate;
                st.leftPaneTab = AppState::LP_Simulation;
                if (st.simManager) st.simManager->shotForcePicker = true;
                sdSettle = 12; ++sdStep; break;
            }
            default:
                st.simDiscShotDone = true;
                std::printf("simdisc: scenario complete (kind=%s)\n",
                            st.simDiscKind == 1 ? "ecad" : "mech");
                std::fflush(stdout);
                break;
        }
    }

    // ---------- CAM native-viewport scenario (CHUDWARE_SHOT=cam) ----------
    // new part -> box 80x60x15 + 4 corner through-holes -> build the CAM job (cam_program) ->
    // adopt the built job exactly as the app drain does -> load
    // toolpaths + framed material removal at mid-cycle. The capture exercises the real
    // Manufacture workspace: native viewport geometry/HUD plus the integrated left controls.
    if (st.wantCam && st.workerStarted && !st.camShotDone && st.frame >= 5) {
        std::string err;
        st.docMirror.newPart(st.worker, err);
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op","add_feature"},{"feature",{
            {"type","box"},{"name","Plate"},{"params",{
                {"length",{{"value",80.0},{"expr",nullptr}}},
                {"width", {{"value",60.0},{"expr",nullptr}}},
                {"height",{{"value",15.0},{"expr",nullptr}}}}},{"centered",true}}}});
        nlohmann::json hole;
        hole["op"] = "add_feature";
        hole["feature"]["type"] = "hole";
        hole["feature"]["name"] = "Bores";
        hole["feature"]["params"]["style"] = "simple";
        hole["feature"]["params"]["standard"] = "custom";
        hole["feature"]["params"]["diameter"] = {{"value", 5.0}, {"expr", nullptr}};
        hole["feature"]["params"]["end"] = "through_all";
        hole["feature"]["params"]["positions"] = {{-30, -20}, {30, -20}, {30, 20}, {-30, 20}};
        hole["feature"]["refs"]["face"] = {{"of", "face"}, {"side", "top"}};
        ops.push_back(hole);
        auto r = st.docMirror.applyOps(st.worker, ops);
        std::printf("cam-shot: part ok=%d rev=%d aicm=%d\n", (int)r.ok, r.revision,
                    (int)!r.aicm_path.empty());
        std::fflush(stdout);
        if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
        // Drive the core CAM recipe (cam_program); cam_* routes straight to the C++ core, so no
        // agent provider is needed.
        nlohmann::json res; std::string e2;
        bool ok = st.worker.call("cam_program",
                       {{"doc_id", st.docMirror.docId()}, {"post", "fanuc"}}, res, e2);
        std::string camId = (ok && res.is_object()) ? res.value("cam_doc_id", std::string()) : std::string();
        std::printf("cam-shot: ok=%d err=%s engaged=%s cam_doc=%s ops=%d lines=%d\n",
                    (int)ok, e2.c_str(),
                    (res.is_object() ? res.value("engaged", std::string()) : std::string("?")).c_str(),
                    camId.c_str(),
                    (res.is_object() ? (int)res.value("op_count", 0) : -1),
                    (res.is_object() ? (int)res.value("line_count", 0) : -1));
        std::fflush(stdout);
        // CHUDWARE_CAM_MACHINE=<library machine>[:<toolhead>] puts that machine on the job and
        // opens the Job Setup machine picker on it.
        if (const char* want = std::getenv("CHUDWARE_CAM_MACHINE"); want && *want && !camId.empty()) {
            const std::string spec = want;
            const size_t colon = spec.find(':');
            const std::string mid = spec.substr(0, colon);
            const std::string head = colon == std::string::npos ? std::string() : spec.substr(colon + 1);
            nlohmann::json applied; std::string e5;
            nlohmann::json params{{"doc_id", camId}, {"kind", "machine"}, {"id", mid}};
            if (!head.empty()) params["head"] = head;
            const bool applyOk = st.worker.call("cam_library_apply", params, applied, e5);
            std::printf("cam-shot: machine %s ok=%d post=%s err=%s\n", spec.c_str(), (int)applyOk,
                        applied.is_object() ? applied.value("post_dialect", std::string()).c_str() : "",
                        e5.c_str());
            std::fflush(stdout);
        }
        ui::camLoadJob(st, camId);                 // adopt like the GL-thread drain
        if (const char* want = std::getenv("CHUDWARE_CAM_MACHINE"); want && *want) {
            const std::string spec = want;
            const size_t colon = spec.find(':');
            ui::camDebugShowMachine(spec.substr(0, colon),
                                    colon == std::string::npos ? std::string() : spec.substr(colon + 1));
        }
        // CHUDWARE_CAM_EDITOR=tool|stock|operation|setup opens that editor instead.
        if (const char* which = std::getenv("CHUDWARE_CAM_EDITOR"); which && *which)
            ui::camDebugShowEditor(which);
        // Wave 3: drive a framed sim + adopt toolpaths synchronously so the headless capture
        // exercises the playhead path (frames -> remnant mesh -> HUD) without waiting on AsyncRpc.
        if (!camId.empty()) {
            nlohmann::json simRes; std::string e3;
            if (st.worker.call("cam_simulate",
                    {{"doc_id", camId}, {"include_field", true},
                     {"options", {{"frames", 8}}}}, simRes, e3))
                ui::camAdoptSimResult(simRes);
            nlohmann::json genRes; std::string e4;
            if (st.worker.call("cam_generate", {{"doc_id", camId}}, genRes, e4))
                ui::camAdoptToolpaths(genRes);
            ui::camDebugSetPlayhead(0.5f);
            std::printf("cam-shot: playhead sim=%d totalT=%.1fs\n", (int)!simRes.is_null(),
                        ui::camPlayTotalTime());
            std::fflush(stdout);
        }
        // Manufacture has no specialized preview/editor window: keep the native 3D viewport as
        // the full central body while the pinned Job Manager / NC Output surfaces own controls.
        st.showRibbon = true; st.ribbonTab = AppState::RT_Manufacture;
        st.activeWorkspace = AppState::Workspace::Manufacture;   // viewport playhead + HUD gate
        st.wantFocusViewport = 0;                  // let the CAM tab stay forward
        st.camShotDone = true;
    }

    // new part -> fuselage-ish bar 80x20x20 -> Flow study (water, 10 deg AoA, coarse) -> run ->
    // wait for the numeric result (and a contour if the selected solver provides one) -> capture.
    // The old frame-0 sequence never got a study (newStudy / run refuse while an engine RPC is in
    // flight), so it "timed out" without solving; the waits below mirror simaudit's. Solve cost:
    // the coarse preset is 48 cells along the longest domain axis (core/sim/flow_run.cpp); this
    // bar at 10 deg AoA spans ~412 x 198 x 185 mm, i.e. a 48 x 24 x 22 lattice (~25k cells) x 1500
    // steps ~= 3.8e7 site updates, a few seconds of D3Q19 even single-threaded. The 120 s cap is
    // headroom for export prep on a loaded machine, not solve time. Prints "flow: PASS ..." or
    // "flow: FAILED [code] ..." and exits non-zero on failure.
    if (st.wantFlow && st.workerStarted && !st.flowShotDone && st.frame >= 5) {
        StudyShot& F = g_flowShot;
        constexpr double kReadyTimeoutS = 30.0, kRunTimeoutS = 30.0;
        static double resultTimeout = 120.0;
        if (st.simManager) st.simManager->tick(st);  // pump so completion lands while we wait
        if (flowSettle > 0) { --flowSettle; }
        else switch (flowStep) {
            case 0: {  // New part + a slender bar (stand-in fuselage/hull)
                F.t0 = pipingNow();
                int rev = 0;
                const std::string why = studyShotBox(st, F, "Hull", 80.0, 20.0, 20.0, rev);
                if (!why.empty()) { studyShotFail(F, "flow", "bar", why); flowStep = 99; break; }
                std::printf("flow: bar 80x20x20 mm doc=%s rev=%d\n", F.docId.c_str(), rev);
                std::fflush(stdout);
                st.yaw = 40; st.pitch = 22; st.zoom = 1.0f;
                F.stepStart = pipingNow();
                flowSettle = 3; ++flowStep; break;
            }
            case 1: {  // Flow study: water, 10 deg AoA, coarse preset
                if (!studyShotReady(st, F, "flow", kReadyTimeoutS)) {
                    if (F.failed) flowStep = 99;
                    break;
                }
                ui::SimManager& sm = *st.simManager;
                st.activeWorkspace = AppState::Workspace::Simulate;
                st.leftPaneTab = AppState::LP_Simulation;
                st.showRibbon = true;
                st.showSimulationTools = true;
                st.ribbonTab = kSaTabFlow;
                F.studyBefore = sm.studyCount();
                sm.handleCommand(st, "sim_new_flow");
                F.stepStart = pipingNow();
                flowStep = 101; break;
            }
            case 101: {
                if (!studyShotReady(st, F, "flow", kReadyTimeoutS)) {
                    if (F.failed) flowStep = 99;
                    break;
                }
                ui::SimManager& sm = *st.simManager;
                st.ribbonTab = kSaTabFlow;
                if (sm.studyCount() != F.studyBefore + 1) {
                    studyShotFail(F, "flow", "study_not_created",
                                  "sim_new_flow added no study (status: " + st.status + ")");
                    flowStep = 99; break;
                }
                sm.configureActiveFlow(st, /*fluid=water*/1, /*aoa*/10.0f, /*sideslip*/0.0f,
                                       /*preset=coarse*/0, /*refAreaMm2*/500.0f, flowShotSpeed());
                std::printf("flow: study configured (water %g m/s, AoA 10, coarse, reference area 500 mm2)\n",
                            flowShotSpeed());
                std::fflush(stdout);
                F.stepStart = pipingNow();
                F.lastTry = 0.0;
                flowSettle = 2; flowStep = 2; break;
            }
            case 2: {  // Run (retried while the engine finishes the setup save)
                if (st.docMirror.docId() != F.docId || !st.simManager) {
                    studyShotFail(F, "flow", "doc_switched", "the scenario's part is no longer active");
                    flowStep = 99; break;
                }
                ui::SimManager& sm = *st.simManager;
                if (!studyShotRun(st, F, "flow", kRunTimeoutS,
                                  [&] { return sm.runUi().running || sm.flowHasResult(); })) {
                    if (F.failed) flowStep = 99;
                    break;
                }
                std::printf("flow: run started (%.1f s after start)\n", pipingNow() - F.t0);
                std::fflush(stdout);
                F.stepStart = pipingNow();
                F.idleSince = 0.0;
                ++flowStep; break;
            }
            case 3: {  // Wait for the numeric result (the LBM route may carry no contour overlay)
                const double now = pipingNow();
                ui::SimManager* sm = st.simManager;
                if (sm && sm->flowHasResult()) {
                    std::printf("flow: PASS numeric=1 colormap=%d legend=%d solve=%.1f s total=%.1f s\n",
                                (int)st.colormapOn, (int)st.legendOn, now - F.stepStart, now - F.t0);
                    std::fflush(stdout);
                    if (flowShotRoute() == "openfoam_page") sm->handleCommand(st, "sim_flow_res");
                    flowSettle = 8;  // let the Results pane settle before the capture
                    flowStep = 99; break;
                }
                // 10 m/s water is too fast for the built-in solver: it offers OpenFOAM instead.
                // CHUDWARE_SHOT_FLOW=openfoam clicks the offer, openfoam_page then opens the
                // Resolution page, otherwise the offer is the picture.
                if (sm && !sm->runUi().running && sm->openfoamOffered()) {
                    if (flowShotRoute().rfind("openfoam", 0) != 0) {
                        std::printf("flow: PASS offered=1 (%s)\n", st.status.c_str());
                        std::fflush(stdout);
                        flowSettle = 8;
                        flowStep = 99;
                    } else if (now - F.stepStart > 60.0) {
                        studyShotFail(F, "flow", "openfoam", "Run with OpenFOAM could not be clicked");
                        flowStep = 99;
                    } else if (const auto* button = shotItem("Run with OpenFOAM"); button || g_flowClick.phase) {
                        if (g_flowClick.click(button ? shotPoint(*button) : g_flowClick.point)) {
                            std::printf("flow: clicked Run with OpenFOAM\n");
                            std::fflush(stdout);
                        }
                        F.idleSince = 0.0;
                        resultTimeout = 3600.0;
                    }
                    break;
                }
                if (sm && sm->runUi().running) {
                    F.idleSince = 0.0;
                } else if (F.idleSince == 0.0) {
                    F.idleSince = now;
                } else if (now - F.idleSince > 10.0) {
                    studyShotFail(F, "flow", "no_result",
                                  "the run ended without a result (status: " + st.status + ")");
                    flowStep = 99; break;
                }
                if (now - F.stepStart > resultTimeout) {
                    studyShotFail(F, "flow", "timeout",
                                  "numeric result did not arrive within " +
                                      std::to_string((int)resultTimeout) + " s (status: " + st.status + ")");
                    flowStep = 99;
                }
                break;
            }
            default:
                st.flowShotDone = true;
                std::printf("flow: scenario complete (%s)\n", F.failed ? "FAILED" : "PASS");
                std::fflush(stdout);
                break;
        }
    }

    // ---------- C19 evalmass scenario (CHUDWARE_SHOT=evalmass) ----------
    if (st.wantEvalMass && st.workerStarted && !st.evalMassShotDone) {
        if (evalSettle > 0) { --evalSettle; }
        else switch (evalStep) {
            case 0: {
                std::string err;
                if (!st.docMirror.newPart(st.worker, err)) {
                    std::fprintf(stderr, "evalmass: new part failed: %s\n", err.c_str());
                    st.evalMassShotDone = true;
                    break;
                }
                st.clearViewportForNewDoc();
                st.addDocTab(false);
                nlohmann::json ops = nlohmann::json::array();
                ops.push_back({{"op","add_feature"},{"feature",{
                    {"type","box"},{"name","Box1"},{"params",{
                        {"length",{{"value",50.0},{"expr",nullptr}}},
                        {"width", {{"value",30.0},{"expr",nullptr}}},
                        {"height",{{"value",20.0},{"expr",nullptr}}}},
                    },{"centered",true}}}});
                auto r = st.docMirror.applyOps(st.worker, ops);
                if (r.ok && !r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
                st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
                std::printf("evalmass: box ok=%d\n", (int)r.ok); std::fflush(stdout);
                evalSettle = 3; ++evalStep; break;
            }
            case 1: {
                const char* which = std::getenv("CHUDWARE_SHOT_EVALUATE");
                const std::string command = which && *which ? which : "eval_mass_props";
                const bool opened = st.evaluateDialogs->handleCommand(st, command);
                std::printf("evalmass: %s opened=%d\n", command.c_str(), (int)opened); std::fflush(stdout);
                // The eval runs async on the dispatch thread; give it frames to drain so the
                // result (mass/volume/CoM/inertia rows) populates before capture. Without this the
                // window is captured while still "Computing" (or 1 frame after), so it never shows
                // the auto-size-to-content behaviour the adaptive-ink fix restores.
                evalSettle = 40; ++evalStep; break;
            }
            default:
                st.evalMassShotDone = true;
                std::printf("evalmass: scenario complete\n"); std::fflush(stdout);
                break;
        }
    }

    // ---------- multi-document scenario (CHUDWARE_SHOT=multidoc) ----------
    runMultidoc(st);

    // ---------- tab-switch perf scenario (CHUDWARE_SHOT=tabperf) ----------
    runTabPerf(st);
    runFramePerf(st);

    // ---------- W17 engineering-drawing scenario (CHUDWARE_SHOT=drawing) ----------
    runDrawing(st);

    // ---------- appearance scenario (CHUDWARE_SHOT=appearance) ----------
    runAppearance(st);

    // ---------- first-run onboarding scenario (CHUDWARE_SHOT=onboarding) ----------
    runOnboarding(st);

    // ---------- guided tour scenario (CHUDWARE_SHOT=startup_tour) ----------
    runStartupTour(st);

    // ---------- Icon pipeline (CHUDWARE_SHOT=iconpipe) ----------
    runIconPipe(st);

    // ---------- RE-28 3DGS splat scenario (CHUDWARE_SHOT=reveng_splat) ----------
    runRevengSplat(st);

    // ---------- workspaces scenario (CHUDWARE_SHOT=workspaces) ----------
    runWorkspaces(st);

    // ---------- motion scenario (CHUDWARE_SHOT=motion) ----------
    runMotion(st);

    // ---------- topology optimization scenario (CHUDWARE_SHOT=topology) ----------
    runTopology(st);

    // ---------- piping / industrial scenario (CHUDWARE_SHOT=piping) ----------
    pipingShotTick(st);
    pipeDrawTick(st);
    simClickTick(st);
    thicknessShotTick(st);
    ui::memSoakTick(st);
    ui::docStallTick(st);
    ui::sketchStallTick(st);
    ui::featureDragTick(st);
    modelHistoryTick(st);
    meshReferenceShotTick(st);

    // ---------- hydraulic circuit scenario (CHUDWARE_SHOT=hydraulics) ----------
    hydraulicsShotTick(st);

    // ---------- saved-demo review (CHUDWARE_SHOT=demoreview) ----------
    demoReviewTick(st);

    // ---------- exploded-view GPU slide + bake (CHUDWARE_SHOT=explode) ----------
    explodeTick(st);

    // ---------- CAD-file open smoke (CHUDWARE_SHOT=dwgopen) ----------
    dwgOpenTick(st);

    // ---------- saved-document capture (CHUDWARE_SHOT=docshot) ----------
    docShotTick(st);

    // ---------- root-scoped chat sessions (CHUDWARE_SHOT=projectchat) ----------
    projectChatTick(st);

    // ---------- mid-run message delivery captions (CHUDWARE_SHOT=steerstatus) ----------
    steerStatusTick(st);
    toolNestTick(st);
    compactUiTick(st);
    chatInlineTick(st);
    composerSpellTick(st);
    copilotUiTick(st);
    copilotShowcaseTick(st);
    textContrastTick(st);
    settingsRouteTick(st);
    selectionActionsTick(st);
    ribbonChoicesTick(st);
    leftColumnTick(st);
    designCalcTick(st);
    modelSettingsTick(st);

    // ---------- live document editing lock / keep-exit / takeover (CHUDWARE_SHOT=agentlock) ----------
    agentLockTick(st);
    assemblyRefreshTick(st);
    presentationTick(st);
    ompGuiTick(st);
    agentLiveTick(st);
    featureStateTick(st);
    uxQualityTick(st);
    scadEditTick(st);
    partsCatalogTick(st);

    // ---------- simulation UI audit (CHUDWARE_SHOT=simaudit) ----------
    simAuditTick(st);

    // ---------- real interactive simulation setup (CHUDWARE_SHOT=siminteractive) ----------
    simInteractiveTick(st);
}

ScenarioRunner::FrameAction ScenarioRunner::endFrame(AppState& st, int dw, int dh,
                                                     const char* screenshotPath) {
    if (fpWant) {
        ++st.frame;
        if (fpDone) writeBackbufferPng(screenshotPath, dw, dh);
        swapScenarioFrame(st.win);
        if (fpDone && (!core::framestats::flushReport() || fpFailed)) {
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
        return fpDone ? FrameAction::Break : FrameAction::Continue;
    }

    // C17 M1 scenario: per-step captures. When the step machine set m1Capture, write the
    // current backbuffer to it (this frame already drew the post-op state) and clear it.
    // The scenario drives its own lifetime; we exit when m1ShotDone is latched AND no capture
    // is pending. (Counts as the "m1" regression-gate screenshot via m1_06_reopen.png copied
    // to the requested path by the gate runner; here we also satisfy the single screenshotPath
    // by writing the last step to it.)
    if (st.wantM1) {
        ++st.frame;
        if (!m1Capture.empty() && m1Settle == 0) {
            // Mirror the final step to the caller-requested screenshotPath.
            const char* mirror = m1Capture.find("m1_06_reopen") != std::string::npos
                               ? screenshotPath : nullptr;
            writeBackbufferPng(m1Capture.c_str(), dw, dh, mirror);
            std::printf("m1 screenshot -> %s (%dx%d)\n", m1Capture.c_str(), dw, dh);
            std::fflush(stdout);
            m1Capture.clear();
        }
        swapScenarioFrame(st.win);
        return st.m1ShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // C18 sketch scenario: identical per-step capture mechanism.
    if (st.wantSketch) {
        ++st.frame;
        // Capture the rendered result after settling, including the animated
        // return from the sketch normal to the pre-sketch 3D camera.
        if (!sketchCapture.empty() && skSettle == 0 && !ui::cameraAnimating()) {
            const char* mirror = sketchCapture.find("sketch_03_solid") != std::string::npos
                               ? screenshotPath : nullptr;
            writeBackbufferPng(sketchCapture.c_str(), dw, dh, mirror);
            std::printf("sketch screenshot -> %s (%dx%d)\n", sketchCapture.c_str(), dw, dh);
            std::fflush(stdout);
            sketchCapture.clear();
        }
        swapScenarioFrame(st.win);
        return st.sketchShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // 3D sketch scenario: identical per-step capture mechanism.
    if (st.wantSketch3d) {
        ++st.frame;
        if (!s3Capture.empty()) {
            const char* mirror = s3Capture.find("sketch3d_02_drag") != std::string::npos
                               ? screenshotPath : nullptr;
            writeBackbufferPng(s3Capture.c_str(), dw, dh, mirror);
            std::printf("sketch3d screenshot -> %s (%dx%d)\n", s3Capture.c_str(), dw, dh);
            std::fflush(stdout);
            s3Capture.clear();
        }
        swapScenarioFrame(st.win);
        return st.sketch3dShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // C20b assembly scenario: identical per-step capture mechanism.
    // C39: a capture waits for async worker calls (eval_interference) to be drained —
    // busy() stays true until the result was applied, so the frame shows the table.
    if (st.wantAsm) {
        ++st.frame;
        if (!asmCapture.empty() && !st.rpc.busy()) {
            const char* mirror = asmCapture.find("asm_01_seated") != std::string::npos
                               ? screenshotPath : nullptr;
            writeBackbufferPng(asmCapture.c_str(), dw, dh, mirror);
            std::printf("asm screenshot -> %s (%dx%d)\n", asmCapture.c_str(), dw, dh);
            std::fflush(stdout);
            asmCapture.clear();
        }
        swapScenarioFrame(st.win);
        return st.asmShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // C19 fea/evalmass shots: drive the async scenario across frames; capture once it's done.
    if (st.wantFea) {
        ++st.frame;
        if (st.feaShotDone) {
            writeBackbufferPng(screenshotPath, dw, dh);
            std::printf("fea screenshot -> %s (%dx%d)\n",
                        screenshotPath ? screenshotPath : "(none)", dw, dh);
            std::fflush(stdout);
            studyShotExit(g_feaShot);  // a failed scenario exits non-zero after its capture
            swapScenarioFrame(st.win);
            return FrameAction::Break;
        }
        swapScenarioFrame(st.win);
        return FrameAction::Continue;
    }
    if (st.wantFlow) {
        ++st.frame;
        if (st.flowShotDone) {
            writeBackbufferPng(screenshotPath, dw, dh);
            std::printf("flow screenshot -> %s (%dx%d)\n",
                        screenshotPath ? screenshotPath : "(none)", dw, dh);
            std::fflush(stdout);
            studyShotExit(g_flowShot);
            swapScenarioFrame(st.win);
            return FrameAction::Break;
        }
        swapScenarioFrame(st.win);
        return FrameAction::Continue;
    }

    // W17 drawing scenario: per-step capture (one shot), wait for the sync RPCs to settle.
    if (st.wantDrawing) {
        ++st.frame;
        if (!dwgCapture.empty() && !st.rpc.busy()) {
            std::error_code ec; std::filesystem::create_directories(dwgSavePath, ec);
            writeBackbufferPng(dwgCapture.c_str(), dw, dh, screenshotPath);
            std::printf("drawing screenshot -> %s (%dx%d)\n", dwgCapture.c_str(), dw, dh);
            std::fflush(stdout);
            dwgCapture.clear();
        }
        swapScenarioFrame(st.win);
        return st.drawingShotDone ? FrameAction::Break : FrameAction::Continue;
    }
    if (st.wantEvalMass) {
        ++st.frame;
        // C39: also wait for the async eval_mass to drain so the window shows values.
        if (st.evalMassShotDone && st.frame > 6 && !st.rpc.busy()) {
            writeBackbufferPng(screenshotPath, dw, dh);
            std::printf("evalmass screenshot -> %s (%dx%d)\n",
                        screenshotPath ? screenshotPath : "(none)", dw, dh);
            std::fflush(stdout);
            swapScenarioFrame(st.win);
            return FrameAction::Break;
        }
        swapScenarioFrame(st.win);
        return FrameAction::Continue;
    }

    // appearance scenario: single capture (mirrored to the caller's --ui-screenshot target),
    // waiting for any async worker call to drain so the modal + preview are settled.
    if (apWant) {
        ++st.frame;
        // A background poll that keeps timing out (an isolated profile with no provider runtime)
        // holds the RPC lane busy indefinitely: after ~10 s of waiting, capture anyway.
        static int s_apWaitFrames = 0;
        s_apWaitFrames = apCapture.empty() ? 0 : s_apWaitFrames + 1;
        if (!apCapture.empty() && (!st.rpc.busy() || s_apWaitFrames > 600)) {
            std::error_code ec; std::filesystem::create_directories(apSavePath, ec);
            writeBackbufferPng(apCapture.c_str(), dw, dh, screenshotPath);
            std::printf("appearance screenshot -> %s (%dx%d)\n", apCapture.c_str(), dw, dh);
            std::fflush(stdout);
            apCapture.clear();
        }
        swapScenarioFrame(st.win);
        return apDone ? FrameAction::Break : FrameAction::Continue;
    }

    // guided tour scenario: one capture per step to scratch/startup_tour_shots.
    if (stWant) {
        ++st.frame;
        if (!stCapture.empty()) {
            writeBackbufferPng(stCapture.c_str(), dw, dh, nullptr);
            std::printf("startup_tour screenshot -> %s (%dx%d)\n", stCapture.c_str(), dw, dh);
            std::fflush(stdout);
            stCapture.clear();
        }
        swapScenarioFrame(st.win);
        return stDone ? FrameAction::Break : FrameAction::Continue;
    }

    // onboarding scenario: the single setup page is captured to scratch/onboarding_shots and
    // mirrored to --ui-screenshot.
    if (obWant) {
        ++st.frame;
        if (!obCapture.empty()) {
            const char* mirror =
                obCapture.find("onboarding_01_setup") != std::string::npos
                    ? screenshotPath
                    : nullptr;
            writeBackbufferPng(obCapture.c_str(), dw, dh, mirror);
            std::printf("onboarding screenshot -> %s (%dx%d)\n",
                        obCapture.c_str(), dw, dh);
            std::fflush(stdout);
            obCapture.clear();
        }
        swapScenarioFrame(st.win);
        return obDone ? FrameAction::Break : FrameAction::Continue;
    }

    // RE-28 reveng_splat scenario: the PNG is rendered + written in tick() (own-FBO drain, like
    // iconpipe), so endFrame only needs to break the loop once the drain has completed. No
    // backbuffer capture here — the splat frame lives in a private FBO, never the default one.
    if (rsWant) {
        ++st.frame;
        return rsDone ? FrameAction::Break : FrameAction::Continue;
    }

    // multidoc scenario: identical per-step capture mechanism. Wait for any async worker call
    // (eval_measure on B) to drain so the captured frame shows the settled state.
    if (st.wantMultidoc) {
        ++st.frame;
        if (!mdCapture.empty() && !st.rpc.busy()) {
            // Mirror the LAST per-step capture to the caller's --ui-screenshot target. The final
            // capture chronologically is multidoc_06_C_restored.png (step 7, the C end of the
            // round-trip); steps 8/9 assert without capturing.
            const char* mirror = mdCapture.find("multidoc_06_C_restored") != std::string::npos
                               ? screenshotPath : nullptr;
            writeBackbufferPng(mdCapture.c_str(), dw, dh, mirror);
            std::printf("multidoc screenshot -> %s (%dx%d)\n", mdCapture.c_str(), dw, dh);
            std::fflush(stdout);
            mdCapture.clear();
        }
        swapScenarioFrame(st.win);
        return st.multidocShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // tabperf scenario: no screenshots — just keep the frame loop alive until the switch
    // hammer finishes, then break so the process exits and stderr can be harvested.
    if (st.wantTabPerf) {
        ++st.frame;
        swapScenarioFrame(st.win);
        return st.tabPerfShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // workspaces scenario: one capture per workspace tab, last capture mirrored to screenshotPath.
    if (st.wantWorkspace) {
        ++st.frame;
        if (!wsCapture.empty()) {
            // Mirror the last workspace capture (AI workspace, step 8) to screenshotPath.
            const char* mirror = wsCapture.find("08_ai") != std::string::npos
                               ? screenshotPath : nullptr;
            writeBackbufferPng(wsCapture.c_str(), dw, dh, mirror);
            std::printf("workspaces: screenshot -> %s (%dx%d)\n", wsCapture.c_str(), dw, dh);
            std::fflush(stdout);
            wsCapture.clear();
        }
        swapScenarioFrame(st.win);
        return st.workspaceShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // motion scenario: three per-step captures (t0 setup, t1 frame0, t2 midpoint).
    if (st.wantMotion) {
        ++st.frame;
        if (!mtCapture.empty()) {
            const char* mirror = mtDone ? screenshotPath : nullptr;
            writeBackbufferPng(mtCapture.c_str(), dw, dh, mirror);
            std::printf("motion: screenshot -> %s (%dx%d)\n", mtCapture.c_str(), dw, dh);
            std::fflush(stdout);
            mtCapture.clear();
        }
        swapScenarioFrame(st.win);
        return st.motionShotDone ? FrameAction::Break : FrameAction::Continue;
    }

    // topology scenario: per-step captures (the final capture is mirrored to --ui-screenshot).
    // A failure latches topoFailed: its capture is written, then the report, then the process
    // exits non-zero so a harness can never read the screenshots as a pass.
    if (topoWant) {
        ++st.frame;
        if (!topoCapture.empty() && (!st.rpc.busy() || ++topoCaptureWait > 600)) {
            std::error_code ec; std::filesystem::create_directories(topoSavePath, ec);
            writeBackbufferPng(topoCapture.c_str(), dw, dh, topoDone ? screenshotPath : nullptr);
            std::printf("topology: screenshot -> %s (%dx%d)\n", topoCapture.c_str(), dw, dh);
            std::fflush(stdout);
            topoReport["captures"].push_back(topoCapture);
            topoCapture.clear();
            topoCaptureWait = 0;
        }
        swapScenarioFrame(st.win);
        if (topoDone && topoCapture.empty()) {
            topoWriteReport();
            if (topoFailed) {
                std::fflush(nullptr);
                core::framestats::flushReport();
                std::_Exit(EXIT_FAILURE);
            }
            return FrameAction::Break;
        }
        return FrameAction::Continue;
    }

    // piping scenario: per-step captures; the final one is mirrored to --ui-screenshot.
    bool simClickBreak = false;
    if (simClickEndFrame(st, dw, dh, screenshotPath, simClickBreak))
        return simClickBreak ? FrameAction::Break : FrameAction::Continue;

    bool pipeDrawBreak = false;
    if (pipeDrawEndFrame(st, dw, dh, screenshotPath, pipeDrawBreak))
        return pipeDrawBreak ? FrameAction::Break : FrameAction::Continue;

    bool pipingBreak = false;
    if (pipingShotEndFrame(st, dw, dh, screenshotPath, pipingBreak))
        return pipingBreak ? FrameAction::Break : FrameAction::Continue;

    bool thicknessBreak = false;
    if (thicknessShotEndFrame(st, dw, dh, screenshotPath, thicknessBreak))
        return thicknessBreak ? FrameAction::Break : FrameAction::Continue;

    bool memSoakBreak = false;
    if (ui::memSoakEndFrame(st, memSoakBreak))
        return memSoakBreak ? FrameAction::Break : FrameAction::Continue;
    bool docStallBreak = false;
    if (ui::docStallEndFrame(st, docStallBreak))
        return docStallBreak ? FrameAction::Break : FrameAction::Continue;
    bool sketchStallBreak = false;
    if (ui::sketchStallEndFrame(st, sketchStallBreak))
        return sketchStallBreak ? FrameAction::Break : FrameAction::Continue;
    bool featureDragBreak = false;
    if (ui::featureDragEndFrame(st, dw, dh, featureDragBreak))
        return featureDragBreak ? FrameAction::Break : FrameAction::Continue;

    bool modelHistoryBreak = false;
    if (modelHistoryEndFrame(st, dw, dh, screenshotPath, modelHistoryBreak))
        return modelHistoryBreak ? FrameAction::Break : FrameAction::Continue;
    bool meshReferenceBreak = false;
    if (meshReferenceShotEndFrame(st, dw, dh, screenshotPath, meshReferenceBreak))
        return meshReferenceBreak ? FrameAction::Break : FrameAction::Continue;

    // hydraulics scenario: same per-step capture + report contract.
    bool hydBreak = false;
    if (hydraulicsShotEndFrame(st, dw, dh, screenshotPath, hydBreak))
        return hydBreak ? FrameAction::Break : FrameAction::Continue;

    // explode: exploded-view captures + report; exits non-zero on failure.
    bool explodeBreak = false;
    if (explodeEndFrame(st, dw, dh, screenshotPath, explodeBreak))
        return explodeBreak ? FrameAction::Break : FrameAction::Continue;

    // demoreview: saved-study captures + report; exits non-zero on failure.
    bool demoBreak = false;
    if (demoReviewEndFrame(st, dw, dh, screenshotPath, demoBreak))
        return demoBreak ? FrameAction::Break : FrameAction::Continue;

    // dwgopen: CAD-file open captures + report; exits non-zero on failure.
    bool dwgBreak = false;
    if (dwgOpenEndFrame(st, dw, dh, screenshotPath, dwgBreak))
        return dwgBreak ? FrameAction::Break : FrameAction::Continue;

    // docshot: one capture of a saved document in a chosen view.
    bool docShotBreak = false;
    if (docShotEndFrame(st, dw, dh, screenshotPath, docShotBreak))
        return docShotBreak ? FrameAction::Break : FrameAction::Continue;

    // projectchat: root/session reconciliation checks + report; exits non-zero on failure.
    bool projectChatBreak = false;
    if (projectChatEndFrame(st, dw, dh, screenshotPath, projectChatBreak))
        return projectChatBreak ? FrameAction::Break : FrameAction::Continue;

    // steerstatus: delivery-caption checks + report; exits non-zero on failure.
    bool steerBreak = false;
    if (steerStatusEndFrame(st, dw, dh, screenshotPath, steerBreak))
        return steerBreak ? FrameAction::Break : FrameAction::Continue;

    // toolnest: nested-call transcript captures + report; exits non-zero on failure.
    bool toolNestBreak = false;
    if (toolNestEndFrame(st, dw, dh, screenshotPath, toolNestBreak))
        return toolNestBreak ? FrameAction::Break : FrameAction::Continue;

    bool compactUiBreak = false;
    if (compactUiEndFrame(st, dw, dh, screenshotPath, compactUiBreak))
        return compactUiBreak ? FrameAction::Break : FrameAction::Continue;

    bool chatInlineBreak = false;
    if (chatInlineEndFrame(st, dw, dh, screenshotPath, chatInlineBreak))
        return chatInlineBreak ? FrameAction::Break : FrameAction::Continue;

    bool composerSpellBreak = false;
    if (composerSpellEndFrame(st, dw, dh, screenshotPath, composerSpellBreak))
        return composerSpellBreak ? FrameAction::Break : FrameAction::Continue;

    bool copilotUiBreak = false;
    if (copilotUiEndFrame(st, dw, dh, screenshotPath, copilotUiBreak))
        return copilotUiBreak ? FrameAction::Break : FrameAction::Continue;

    bool copilotShowcaseBreak = false;
    if (copilotShowcaseEndFrame(st, dw, dh, screenshotPath, copilotShowcaseBreak))
        return copilotShowcaseBreak ? FrameAction::Break : FrameAction::Continue;

    bool textContrastBreak = false;
    if (textContrastEndFrame(st, dw, dh, screenshotPath, textContrastBreak))
        return textContrastBreak ? FrameAction::Break : FrameAction::Continue;

    bool selectionActionsBreak = false;
    if (selectionActionsEndFrame(st, dw, dh, screenshotPath, selectionActionsBreak))
        return selectionActionsBreak ? FrameAction::Break : FrameAction::Continue;
    bool ribbonChoicesBreak = false;
    if (ribbonChoicesEndFrame(st, dw, dh, screenshotPath, ribbonChoicesBreak))
        return ribbonChoicesBreak ? FrameAction::Break : FrameAction::Continue;
    bool leftColumnBreak = false;
    if (leftColumnEndFrame(st, dw, dh, screenshotPath, leftColumnBreak))
        return leftColumnBreak ? FrameAction::Break : FrameAction::Continue;
    bool designCalcBreak = false;
    if (designCalcEndFrame(st, dw, dh, screenshotPath, designCalcBreak))
        return designCalcBreak ? FrameAction::Break : FrameAction::Continue;

    bool settingsRouteBreak = false;
    if (settingsRouteEndFrame(st, dw, dh, screenshotPath, settingsRouteBreak))
        return settingsRouteBreak ? FrameAction::Break : FrameAction::Continue;

    bool modelSettingsBreak = false;
    if (modelSettingsEndFrame(st, dw, dh, screenshotPath, modelSettingsBreak))
        return modelSettingsBreak ? FrameAction::Break : FrameAction::Continue;

    bool agentLockBreak = false;
    if (agentLockEndFrame(st, dw, dh, screenshotPath, agentLockBreak))
        return agentLockBreak ? FrameAction::Break : FrameAction::Continue;
    bool assemblyRefreshBreak = false;
    if (assemblyRefreshEndFrame(st, dw, dh, screenshotPath, assemblyRefreshBreak))
        return assemblyRefreshBreak ? FrameAction::Break : FrameAction::Continue;

    bool presentationBreak = false;
    if (presentationEndFrame(st, dw, dh, screenshotPath, presentationBreak))
        return presentationBreak ? FrameAction::Break : FrameAction::Continue;
    bool ompGuiBreak = false;
    if (ompGuiEndFrame(st, dw, dh, screenshotPath, ompGuiBreak))
        return ompGuiBreak ? FrameAction::Break : FrameAction::Continue;
    bool agentLiveBreak = false;
    if (agentLiveEndFrame(st, dw, dh, screenshotPath, agentLiveBreak))
        return agentLiveBreak ? FrameAction::Break : FrameAction::Continue;

    bool featureStateBreak = false;
    if (featureStateEndFrame(st, dw, dh, screenshotPath, featureStateBreak))
        return featureStateBreak ? FrameAction::Break : FrameAction::Continue;
    bool uxQualityBreak = false;
    if (uxQualityEndFrame(st, dw, dh, screenshotPath, uxQualityBreak))
        return uxQualityBreak ? FrameAction::Break : FrameAction::Continue;
    bool scadEditBreak = false;
    if (scadEditEndFrame(st, dw, dh, screenshotPath, scadEditBreak))
        return scadEditBreak ? FrameAction::Break : FrameAction::Continue;
    bool partsCatalogBreak = false;
    if (partsCatalogEndFrame(st, dw, dh, screenshotPath, partsCatalogBreak))
        return partsCatalogBreak ? FrameAction::Break : FrameAction::Continue;

    // simaudit: per-state captures + report; exits non-zero on any ID conflict.
    bool saBreak = false;
    if (simAuditEndFrame(st, dw, dh, screenshotPath, saBreak))
        return saBreak ? FrameAction::Break : FrameAction::Continue;

    bool interactiveBreak = false;
    if (simInteractiveEndFrame(st, dw, dh, screenshotPath, interactiveBreak))
        return interactiveBreak ? FrameAction::Break : FrameAction::Continue;

    return FrameAction::None;
}

}  // namespace ui
