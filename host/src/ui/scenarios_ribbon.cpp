// CHUDWARE_SHOT=ribbon_choices: the promoted Features buttons, the sketch labels, remembered split
// buttons and optional tabs, driven with real mouse input over a real part.
#include "scenarios_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "metrics.h"
#include "property_manager.h"
#include "sketch_mode.h"
#include "ui_audit.h"
#include "viewport_panel.h"

namespace scenario_detail {

static struct RibbonChoicesShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0, since = 0;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_ribbonChoices;

void ribbonChoicesTick(AppState& st) {
    auto& s = g_ribbonChoices;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "ribbon_choices") == 0;
        if (!s.want) return;
        s.dir = "scratch/ribbon_choices_shots";
        std::filesystem::create_directories(s.dir);
        s.started = pipingNow();
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    const auto check = [&](const char* name, bool ok, nlohmann::json evidence = {}) {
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
    const auto next = [&](int settle = 12) { ++s.step; s.settle = settle; s.since = pipingNow(); };
    const auto shoot = [&](const char* name) { s.capture = s.dir + "/" + name + ".png"; };
    // Off the ribbon, so no tooltip covers a capture.
    const auto park = [&]() {
        ImVec2 lo, hi;
        ui::viewportClearRect(lo, hi);
        ImGui::GetIO().AddMousePosEvent((lo.x + hi.x) * 0.5f, hi.y - ui::metrics::px(60));
    };
    const auto shown = [](const char* cmd) {
        const auto* item = uxRibbonItem(cmd);
        return item && item->value("visible", false);
    };
    // An icon tile is square; a labeled button is at least twice as wide.
    const auto labeled = [&](const char* cmd) {
        const auto* item = uxRibbonItem(cmd);
        if (!item || !item->value("visible", false)) return false;
        const auto& r = (*item)["rect"];
        return r[2].get<float>() - r[0].get<float>() > ui::metrics::px(44);
    };
    const auto click = [&](const nlohmann::json* item, int button = 0) {
        if (s.input.phase) return s.input.click(s.input.point, false, button);
        return item && s.input.click(shotPoint(*item), false, button);
    };
    const auto tab = [](const char* name) { return shotItem(name, true, "##RibbonBar"); };
    const auto menuRow = [](const char* name) { return shotItem(name, true, "##Popup_"); };
    std::string err;

    switch (s.step) {
    case 0: {
        st.starterTried = true;
        st.activeWorkspace = AppState::Workspace::Model;
        if (!check("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                {"params", {{"length", 60.0}, {"width", 40.0}, {"height", 20.0},
                            {"centered", true}}}}}}}));
        if (!check("build_part", r.ok && !r.aicm_path.empty() && st.loadDocMesh(r.aicm_path, err),
                   {{"error", r.error_message}, {"mesh", err}})) return;
        st.ribbonTab = AppState::RT_Features;
        next(30); return;
    }
    case 1:
        if (!check("cuts_and_chamfer_have_buttons",
                   shown("extrude_cut") && shown("revolve_cut") && shown("chamfer") &&
                       !uxRibbonDropItem("extrude_boss") && !uxRibbonDropItem("fillet") &&
                       uxRibbonDropItem("sweep_boss"))) return;
        shoot("features"); next(); return;
    case 2:
        if (click(uxRibbonItem("chamfer"))) next(20);
        return;
    case 3:
        if (!check("chamfer_opens_in_one_click", st.propertyManager->active() &&
                       st.propertyManager->activeFormType() == "chamfer")) return;
        st.propertyManager->cancelEdits(st);
        park();
        next(20); return;
    case 4: {
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", nlohmann::json::array()},
                            {"constraints", nlohmann::json::array()}}}}}}}));
        const std::string id = r.id_map.is_object() ? r.id_map.value("$0", std::string()) : "";
        if (!check("sketch_starts", r.ok && !id.empty() && st.sketchMode->enterForFeature(st, id),
                   {{"error", r.error_message}})) return;
        next(40); return;
    }
    case 5:
        if (!st.sketchMode->active()) {
            if (pipingNow() - s.since > 10.0) check("sketch_open", false);
            return;
        }
        shoot("sketch"); next(); return;
    case 6:
        // The everyday edits keep their names at every width the ribbon is meant for.
        if (!check("everyday_edits_keep_labels", labeled("sk_trim") && labeled("sk_offset_ent"),
                   {{"trim", labeled("sk_trim")}, {"offset", labeled("sk_offset_ent")},
                    {"transform", labeled("sk_move")}, {"text", labeled("sk_text")}})) return;
        next(); return;
    case 7:
        if (click(uxRibbonDropItem("sk_rect_corner"))) next();
        return;
    case 8:
        if (click(uxRibbonPopupRow("sk_parallelogram", "##fr"))) next();
        return;
    case 9: {
        const auto it = st.settings.ribbonVariants.find("sk_rect_corner");
        if (!check("choice_is_remembered", it != st.settings.ribbonVariants.end() &&
                       it->second == "sk_parallelogram")) return;
        // What the next session reads back.
        saveSettings(st.settings);
        Settings later;
        loadSettings(later);
        if (!check("choice_survives_a_restart", later.ribbonVariants == st.settings.ribbonVariants))
            return;
        park();
        next(); return;
    }
    case 10:
        shoot("remembered_choice"); next(); return;
    case 11:
        st.ribbonDispatch("sketch_cancel");
        next(30); return;
    case 12:
        if (st.sketchMode->active()) return;
        st.ribbonTab = AppState::RT_Surfaces;
        next(); return;
    case 13:
        if (click(tab("Weldments"), 1)) next();
        return;
    case 14:
        if (!check("tab_menu_lists_optional_tabs", menuRow("Sheet Metal") && menuRow("Weldments") &&
                       menuRow("Surfaces") && !menuRow("Features"))) return;
        shoot("tab_menu"); next(); return;
    case 15:
        if (click(menuRow("Surfaces"))) next();
        return;
    case 16: {
        saveSettings(st.settings);
        Settings later;
        loadSettings(later);
        if (!check("hidden_tab_leaves_the_row", !tab("Surfaces") && tab("Weldments") &&
                       st.ribbonTab == AppState::RT_Features &&
                       later.ribbonHiddenTabs.count("Surfaces") == 1)) return;
        shoot("tab_hidden"); next(); return;
    }
    case 17:
        if (click(tab("Evaluate"), 1)) next();
        return;
    case 18:
        if (click(menuRow("Surfaces"))) next();
        return;
    case 19:
        if (!check("tab_comes_back", tab("Surfaces") && st.settings.ribbonHiddenTabs.empty())) return;
        st.ribbonTab = AppState::RT_Appearance;
        next(); return;
    case 20:
        if (!check("appearance_has_no_display_styles", shown("appr_color") && !shown("display_shaded")))
            return;
        shoot("appearance"); next(); return;
    case 21:
        st.ribbonTab = AppState::RT_Evaluate;
        next(); return;
    case 22:
        if (!check("evaluate_has_no_profiler", shown("eval_measure") && !shown("prof_toggle"))) return;
        s.done = true; return;
    }
}

bool ribbonChoicesEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_ribbonChoices;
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
        std::printf("[ribbon-choices] %s, %zu checks\n", s.failed ? "FAIL" : "PASS", s.checks.size());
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
