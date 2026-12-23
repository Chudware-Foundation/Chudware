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
    nlohmann::json one;  // CHUDWARE_CALC_CASE: {"name", "find", "set": [["input key", "text or choice"], ...]}
    nlohmann::json item;
    size_t field = 0;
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
        if (const char* one = std::getenv("CHUDWARE_CALC_CASE")) s.one = nlohmann::json::parse(one, nullptr, false);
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

    // Steps 100 on work the single case instead of the bolts and the shaft.
    if (s.one.is_object() && s.step == 2) s.step = 100;
    const auto& set = s.one.is_object() ? s.one["set"] : s.one;
    const std::string key = s.field < set.size() ? set[s.field][0].get<std::string>() : "";
    const std::string value = s.field < set.size() ? set[s.field][1].get<std::string>() : "";
    // The box of one input, found by the input's key: labels are painted, not items.
    const auto control = [&]() -> const nlohmann::json* {
        for (const auto& pane : ui::audit::observedWindows()) {
            const std::string name = pane.value("window", std::string());
            const ImGuiWindow* window = name.find("calc_form") == std::string::npos ? nullptr : ImGui::FindWindowByName(name.c_str());
            if (!window) continue;
            for (const char* group : {"main", "more"})
                for (const char* box : {"##v", "##t", "##combo"})
                    if (ui::audit::observedItemById(ImHashStr(box, 0, ImHashStr(key.c_str(), 0, ImHashStr(group, 0, window->ID))), name, s.item))
                        return &s.item;
        }
        return nullptr;
    };
    const auto park = [&] {  // no tooltip covers the answer
        ImGui::GetIO().AddMousePosEvent(ImGui::GetIO().DisplaySize.x * 0.5f, ImGui::GetIO().DisplaySize.y - 4.0f);
    };

    switch (s.step) {
    case 100:
        if (pipingNow() - s.since < 12.0) return;  // the first answer waits behind the app's own start
        if (click(shotItem("##find", true, "calc_list"))) next();
        return;
    case 101: type(s.one["find"].get<std::string>().c_str()); next(); return;
    case 102:
        if (click(shotItem("##kit_rowhit", true, "calc_list"))) next(40);
        return;
    case 103: {
        if (s.field >= set.size()) { s.step = 113; return; }
        const auto* item = control();
        if (!item) {
            if (pipingNow() - s.since > 20.0) check(("field " + key).c_str(), false);
            return;
        }
        if (!item->value("visible", false) && !s.input.phase) { shotScrollTo(key.c_str(), "calc_form", false, item); return; }
        if (click(item)) next();
        return;
    }
    case 104: {
        const auto* item = control();
        if (item && shotLabel(*item, "##combo")) {
            const auto* choice = shotItem(value.c_str(), true, "##Combo");
            if (!choice && pipingNow() - s.since > 20.0) { check(("choice " + value).c_str(), false); return; }
            if ((choice || s.input.phase) && click(choice)) next();
            return;
        }
        auto& io = ImGui::GetIO();  // replace what the field holds
        for (const ImGuiKey k : {ImGuiMod_Ctrl, ImGuiKey_A}) io.AddKeyEvent(k, true);
        for (const ImGuiKey k : {ImGuiKey_A, ImGuiMod_Ctrl}) io.AddKeyEvent(k, false);
        type(value.c_str());
        next(); return;
    }
    case 105:
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, true);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Enter, false);
        ++s.field;
        s.step = 103; s.settle = 20; s.since = pipingNow(); return;
    case 113:  // show the form from its top
        if (const auto* copy = shotItem("Copy report", true, "calc_answer")) {
            const ImVec2 at = shotPoint(*copy);
            ImGui::GetIO().AddMousePosEvent(at.x - 330.0f, at.y + 80.0f);
        }
        next(4); return;
    case 114: ImGui::GetIO().AddMouseWheelEvent(0.0f, 80.0f); next(4); return;
    case 115: park(); s.step = 106; s.settle = 60; s.since = pipingNow(); return;
    case 106: answered(s.one["name"].get<std::string>().c_str()); return;
    case 107:
        if (const auto* copy = shotItem("Copy report", true, "calc_answer")) {
            const ImVec2 at = shotPoint(*copy);
            ImGui::GetIO().AddMousePosEvent(at.x, at.y + 80.0f);
        }
        next(4); return;
    case 108: ImGui::GetIO().AddMouseWheelEvent(0.0f, -6.0f); next(30); return;
    case 109: s.capture = s.dir + "/" + s.one["name"].get<std::string>() + "_checks.png"; next(); return;
    case 110: ImGui::GetIO().AddMouseWheelEvent(0.0f, -80.0f); next(30); return;
    case 111: s.capture = s.dir + "/" + s.one["name"].get<std::string>() + "_end.png"; next(); return;
    case 112: s.done = true; return;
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
