// CHUDWARE_SHOT=controls: the File menu under the mouse, then one window of plain ImGui:: calls, to
// see that a control looks the same with or without ui::kit.
#include "scenarios_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "ui_audit.h"
#include "widgets/kit.h"
#include "imgui_internal.h"
#include "scenarios.h"

namespace scenario_detail {

static struct ControlsShot {
    bool init = false, want = false, done = false, failed = false, combo = false;
    int step = 0, settle = 0;
    double started = 0;
    ImVec2 comboAt;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_controls;

}  // namespace scenario_detail

namespace ui {

void drawControlsShot() {
    if (scenario_detail::g_controls.step < 5) return;
    static bool on = true, off = false;
    static int mode = 0, sort = 1;
    static float size = 12.0f;
    static char text[32] = "Bracket";
    static const char* const kSorts[] = {"Name", "Date changed", "Size"};
    const float w = 440.0f * ui::uiScale;
    ImGui::SetNextWindowPos(ImVec2(60.0f * ui::uiScale, 200.0f * ui::uiScale), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w, 0.0f), ImGuiCond_Always);
    if (ImGui::Begin("Controls", nullptr, ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize)) {
        ImGui::Button("Button");
        ImGui::SameLine();
        ImGui::SmallButton("Small button");
        ImGui::SameLine();
        ImGui::ArrowButton("##next", ImGuiDir_Right);
        ImGui::SameLine();
        ui::kit::secondaryButton("Kit button");
        ImGui::BeginDisabled();
        ImGui::Button("Disabled");
        ImGui::EndDisabled();
        ImGui::SetNextItemWidth(w * 0.5f);
        ImGui::InputText("Name", text, sizeof(text));
        ImGui::SetNextItemWidth(w * 0.5f);
        ImGui::DragFloat("Size", &size, 0.1f, 0.0f, 100.0f, "%.1f mm");
        ImGui::Checkbox("Checked", &on);
        ImGui::SameLine();
        ImGui::Checkbox("Not checked", &off);
        ImGui::RadioButton("First", &mode, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Second", &mode, 1);
        if (ImGui::TreeNodeEx("Tree row", ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
            ImGui::Selectable("Selected row", true);
            ImGui::Selectable("Plain row", false);
            ImGui::TreePop();
        }
        ui::kit::disclosure("Advanced overrides");
        if (ImGui::BeginTable("##table", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Value");
            ui::kit::tableHeaders();
            for (const char* row : {"width", "height", "depth"}) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted("40 mm");
            }
            ImGui::EndTable();
        }
        ui::kit::progressBar(0.4f, "Copying");
        ImGui::SetNextItemWidth(w * 0.5f);
        ImGui::Combo("Sort by", &sort, kSorts, IM_ARRAYSIZE(kSorts));
        scenario_detail::g_controls.comboAt = {ImGui::GetItemRectMin().x + 8.0f,
                                               ImGui::GetItemRectMin().y + 8.0f};
        scenario_detail::g_controls.combo = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId);
    }
    ImGui::End();
}

}  // namespace ui

namespace scenario_detail {

void controlsTick(AppState& st) {
    auto& s = g_controls;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "controls") == 0;
        if (!s.want) return;
        s.dir = "scratch/controls_shots";
        std::filesystem::create_directories(s.dir);
        s.started = pipingNow();
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    // Headless backends may report an absent mouse between frames; hold it over the menu row.
    if (s.step == 2) ImGui::GetIO().AddMousePosEvent(s.input.point.x, s.input.point.y);
    const auto check = [&](const char* name, bool ok) {
        s.checks.push_back({{"name", name}, {"ok", ok}, {"step", s.step}});
        if (!ok) {
            s.checks.back()["items"] = ui::audit::observedItems();
            s.failed = s.done = true;
        }
        return ok;
    };
    if (pipingNow() - s.started > 60.0) { check("timeout", false); return; }
    if (st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto next = [&](int settle = 12) { ++s.step; s.settle = settle; };
    const auto shoot = [&](const char* name) { s.capture = s.dir + "/" + name + ".png"; };
    const auto click = [&](const nlohmann::json* item) {
        if (s.input.phase) return s.input.click(s.input.point);
        return item && s.input.click(shotPoint(*item));
    };

    switch (s.step) {
    case 0:
        if (click(shotItem("##tb_file"))) next();
        return;
    case 1: {
        const auto* item = shotItem("New");
        if (!item) return;
        s.input.point = shotPoint(*item);
        next(); return;
    }
    case 2: {
        const ImGuiWindow* menu = GImGui->HoveredWindow;
        if (!check("the_menu_is_under_the_mouse", menu && (menu->Flags & ImGuiWindowFlags_Popup) &&
                       GImGui->HoveredIdPreviousFrame != 0)) return;
        shoot("file_menu"); next(); return;
    }
    case 3:
        if (s.input.key(ImGuiKey_Escape)) next();
        return;
    case 4:
        next(); return;
    case 5:
        shoot("controls"); next(); return;
    case 6:
        // A combo reports no label to the audit, so its place comes from the window itself.
        if (s.input.click(s.input.phase ? s.input.point : s.comboAt)) next();
        return;
    case 7:
        if (!check("the_list_opens", s.combo)) return;
        shoot("combo"); next(); return;
    case 8:
        s.done = true; return;
    }
}

bool controlsEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_controls;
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
        std::printf("[controls] %s, %zu checks\n", s.failed ? "FAIL" : "PASS", s.checks.size());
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
