// CHUDWARE_SHOT=nothing_open: the app with no document open, at launch and after the last tab
// closes, driven with real mouse input.
#include "scenarios_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../app_commands.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "property_manager.h"
#include "ribbon_def.h"
#include "sketch_mode.h"
#include "ui_audit.h"
#include "workspace_home.h"

namespace scenario_detail {

static struct NothingOpenShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_nothingOpen;

void nothingOpenTick(AppState& st) {
    using WS = AppState::Workspace;
    auto& s = g_nothingOpen;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "nothing_open") == 0;
        if (!s.want) return;
        s.dir = "scratch/nothing_open_shots";
        std::filesystem::create_directories(s.dir);
        s.started = pipingNow();
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    const auto check = [&](const std::string& name, bool ok, nlohmann::json evidence = {}) {
        s.checks.push_back({{"name", name}, {"ok", ok}, {"step", s.step}, {"evidence", evidence}});
        if (!ok) {
            s.checks.back()["items"] = ui::audit::observedItems();
            s.failed = s.done = true;
        }
        return ok;
    };
    if (pipingNow() - s.started > 60.0) { check("timeout", false); return; }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto next = [&](int settle = 12) { ++s.step; s.settle = settle; };
    const auto shoot = [&](const std::string& name) { s.capture = s.dir + "/" + name + ".png"; };
    const auto click = [&](const nlohmann::json* item, int button = 0) {
        if (s.input.phase) return s.input.click(s.input.point, false, button);
        return item && s.input.click(shotPoint(*item), false, button);
    };
    const auto nothingOpen = [&](const std::string& when) {
        const bool planes = st.planeVisEff[0] || st.planeVisEff[1] || st.planeVisEff[2];
        return check(when, st.docTabs.empty() && st.activeTab == -1 && !st.docMirror.hasDoc() &&
                               st.startupPhase.empty() && !planes,
                     {{"tabs", st.docTabs.size()}, {"active", st.activeTab},
                      {"doc", st.docMirror.docId()}, {"startup", st.startupPhase}, {"planes", planes}});
    };
    const auto refused = [&]() {
        for (const char* id : {"extrude_boss", "sketch_new", "sm_base_flange"}) {
            const auto a = ui::commandAvailability(id, ui::commandContext(st));
            if (!check(std::string("refuses_") + id, a.visible && !a.enabled && a.reason,
                       {{"reason", a.reason ? a.reason : ""}}))
                return false;
            st.ribbonDispatch(id);
        }
        return check("no_form_or_sketch_started", !st.propertyManager->active() &&
                                                      !st.sketchMode->active() && !st.sketchPlanePickActive);
    };
    static const struct { WS ws; const char* name; } kOthers[] = {
        {WS::Drawing, "drawing"}, {WS::Simulate, "simulate"}, {WS::Electronics, "electronics"},
        {WS::Manufacture, "manufacture"}};

    switch (s.step) {
    case 0:
        st.activeWorkspace = WS::Model;
        next(30); return;
    case 1:
        if (!nothingOpen("launch_opens_nothing") || !check("launch_home", ui::workspaceHomeActive(st)) ||
            !refused())
            return;
        shoot("launch"); next(); return;
    case 2:
        if (click(shotItem("New Part"))) next();
        return;
    case 3:
        if (!st.docMirror.hasDoc()) return;
        if (!check("new_part_opens_one_tab", st.docTabs.size() == 1 && !ui::workspaceHomeActive(st),
                   {{"tabs", st.docTabs.size()}}) ||
            !check("sketch_offered", ui::commandAvailability("sketch_new", ui::commandContext(st)).enabled))
            return;
        shoot("new_part"); next(); return;
    case 4:
        if (click(shotItem("##tab"), ImGuiMouseButton_Middle)) next(30);
        return;
    case 5:
        if (!nothingOpen("closing_the_last_tab_opens_nothing") ||
            !check("closed_home", ui::workspaceHomeActive(st)) || !refused())
            return;
        shoot("closed"); next(); return;
    default: {
        const size_t i = (size_t)(s.step - 6) / 2;
        if (i >= std::size(kOthers)) { s.done = true; return; }
        if ((s.step - 6) % 2 == 0) { st.activeWorkspace = kOthers[i].ws; next(30); return; }
        if (!nothingOpen(std::string(kOthers[i].name) + "_opens_nothing") ||
            !check(std::string(kOthers[i].name) + "_stays", st.activeWorkspace == kOthers[i].ws))
            return;
        shoot(kOthers[i].name); next(); return;
    }
    }
}

bool nothingOpenEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_nothingOpen;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty()) {
        writeBackbufferPng(s.capture.c_str(), dw, dh, nullptr);
        s.capture.clear();
    }
    done = s.done;
    if (done) {
        writeBackbufferPng((s.dir + "/final.png").c_str(), dw, dh, screenshotPath);
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << nlohmann::json({{"ok", !s.failed}, {"checks", s.checks}}).dump(2) << '\n';
        out.close();
        std::printf("[nothing-open] %s, %zu checks\n", s.failed ? "FAIL" : "PASS", s.checks.size());
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    swapScenarioFrame(st.win);
    return true;
}

}  // namespace scenario_detail
