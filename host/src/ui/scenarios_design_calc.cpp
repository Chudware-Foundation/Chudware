// CHUDWARE_SHOT=design_calc: the Design Calculators window, opened from its ribbon command and driven
// with real mouse and keyboard input against the real engine.
#include "scenarios_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "ui_audit.h"

namespace scenario_detail {

static struct DesignCalcShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0, since = 0;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_designCalc;

void designCalcTick(AppState& st) {
    auto& s = g_designCalc;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "design_calc") == 0;
        if (!s.want) return;
        s.dir = "scratch/design_calc_shots";
        std::filesystem::create_directories(s.dir);
        s.started = pipingNow();
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    const auto check = [&](const char* name, bool ok) {
        s.checks.push_back({{"name", name}, {"ok", ok}, {"step", s.step}});
        if (!ok) {
            s.checks.back()["items"] = ui::audit::observedItems();
            s.failed = s.done = true;
        }
        return ok;
    };
    if (pipingNow() - s.started > 240.0) { check("timeout", false); return; }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto next = [&](int settle = 20) { ++s.step; s.settle = settle; s.since = pipingNow(); };
    const auto click = [&](const nlohmann::json* item) {
        if (s.input.phase) return s.input.click(s.input.point);
        return item && s.input.click(shotPoint(*item));
    };
    const auto type = [&](const char* text) { ImGui::GetIO().AddInputCharactersUTF8(text); };
    // Waits for the engine's answer to be on screen, then captures it.
    const auto answered = [&](const char* name) {
        if (!shotItem("Copy report", true, "calc_answer")) {
            if (pipingNow() - s.since > 60.0) check(name, false);
            return;
        }
        check(name, true);
        s.capture = s.dir + "/" + name + ".png";
        next();
    };

    switch (s.step) {
    case 0:
        st.starterTried = true;
        st.activeWorkspace = AppState::Workspace::Model;
        st.ribbonDispatch("eval_calculators");
        next(); return;
    case 1:
        // The form comes with the engine's first answer; with no load yet it asks for one.
        if (shotItem("##v", true, "calc_form")) next();
        else if (pipingNow() - s.since > 120.0) check("form", false);
        return;
    case 2:
        if (pipingNow() - s.since < 12.0) return;  // the first answer waits behind the app's own start
        s.capture = s.dir + "/start.png";
        next(); return;
    case 3:
    case 15:
        if (click(shotItem("##v", true, "calc_form"))) next();
        return;
    case 4: type("4000"); next(); return;
    case 16: type("40"); next(); return;
    case 5:
    case 17:
        // The pointer goes to the status bar, so no tooltip covers the answer.
        ImGui::GetIO().AddMousePosEvent(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y - 4.0f);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
        next(); return;
    case 6: answered("bolts"); return;
    case 7:
        // Reading on: the checks, then the equations.
        if (const auto* copy = shotItem("Copy report", true, "calc_answer")) {
            const ImVec2 at = shotPoint(*copy);
            ImGui::GetIO().AddMousePosEvent(at.x, at.y + 80.0f);
        }
        next(4); return;
    case 8:
    case 10:
        ImGui::GetIO().AddMouseWheelEvent(0.0f, s.step == 8 ? -6.0f : -40.0f);
        next(30); return;
    case 9: s.capture = s.dir + "/bolts_checks.png"; next(); return;
    case 11: s.capture = s.dir + "/bolts_equations.png"; next(); return;
    case 12:
        if (click(shotItem("##find", true, "calc_list"))) next();
        return;
    case 13:
        type("shaft diameter");
        next(); return;
    case 14:
        if (click(shotItem("##kit_rowhit", true, "calc_list"))) next(40);
        return;
    case 18: answered("shaft"); return;
    case 19: s.done = true; return;
    }
}

bool designCalcEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_designCalc;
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
        std::printf("[design-calc] %s, %zu checks\n", s.failed ? "FAIL" : "PASS", s.checks.size());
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
