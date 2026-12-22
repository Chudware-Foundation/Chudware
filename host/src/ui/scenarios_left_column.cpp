// CHUDWARE_SHOT=left_column: Configurations, Equations, Measure and sketch relations in the left
// column, driven with real mouse input over a real part.
#include "scenarios_internal.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "evaluate_dialogs.h"
#include "property_manager.h"
#include "sketch_mode.h"
#include "ui_audit.h"
#include "imgui_internal.h"
#include "widgets/sketch_relations_strip.h"

namespace scenario_detail {

static struct LeftColumnShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0, since = 0;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_leftColumn;

void leftColumnTick(AppState& st) {
    auto& s = g_leftColumn;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "left_column") == 0;
        if (!s.want) return;
        s.dir = "scratch/left_column_shots";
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
    const auto click = [&](const nlohmann::json* item) {
        if (s.input.phase) return s.input.click(s.input.point);
        return item && s.input.click(shotPoint(*item));
    };
    const auto clickWorld = [&](float x, float y, float z, bool ctrl = false) {
        const float world[3] = {x, y, z};
        ImVec2 at;
        if (!s.input.phase && !sceneShotPoint(st, world, at)) return false;
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, ctrl);
        if (!s.input.click(s.input.phase ? s.input.point : at)) return false;
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        return true;
    };
    const auto inColumn = [](const char* label) {
        return shotItem(label, true, "FeatureManager##LeftPane");
    };
    // The column's nth tab: Explorer, Feature Manager, Configurations, Changes.
    const auto railTab = [](size_t n) -> const nlohmann::json* {
        std::vector<const nlohmann::json*> tabs;
        for (const auto& item : ui::audit::observedItems())
            if (item["label"] == "##lp_tab" &&
                item["window"].get_ref<const std::string&>().find("##lp_tabstrip") != std::string::npos)
                tabs.push_back(&item);
        std::sort(tabs.begin(), tabs.end(), [](const nlohmann::json* a, const nlohmann::json* b) {
            return (*a)["rect"][0].get<float>() < (*b)["rect"][0].get<float>();
        });
        return n < tabs.size() ? tabs[n] : nullptr;
    };
    // The open tool's own buttons, counted from the right: close, then pop out.
    const auto toolButton = [](size_t n) -> const nlohmann::json* {
        std::vector<const nlohmann::json*> buttons;
        for (const auto& item : ui::audit::observedItems())
            if (item["label"] == "##kit_iconhit" && item["window"] == "FeatureManager##LeftPane")
                buttons.push_back(&item);
        std::sort(buttons.begin(), buttons.end(), [](const nlohmann::json* a, const nlohmann::json* b) {
            return (*a)["rect"][0].get<float>() > (*b)["rect"][0].get<float>();
        });
        return n < buttons.size() ? buttons[n] : nullptr;
    };
    const auto floating = [](const char* name) {
        const ImGuiWindow* w = ImGui::FindWindowByName(name);
        return w && w->WasActive;
    };
    const auto equationsDocked = [&]() { return inColumn("##add_name") && !floating("Equations"); };
    const auto measureDocked = [&]() {
        return inColumn("Clear selection") && !floating("Measure###eval_measure");
    };
    // The relations offered in the column, top to bottom.
    const auto offers = []() {
        std::vector<const nlohmann::json*> rows;
        for (const auto& item : ui::audit::observedItems())
            if (item["label"] == "##add" && item.value("visible", false) &&
                item["window"].get_ref<const std::string&>().find("FeatureManager##LeftPane") !=
                    std::string::npos)
                rows.push_back(&item);
        return rows;
    };
    const auto parallels = [&]() {
        int n = 0;
        for (const auto& f : st.docMirror.tree().value("features", nlohmann::json::array()))
            for (const auto& c : f.value("params", nlohmann::json::object())
                                     .value("constraints", nlohmann::json::array()))
                n += c.value("type", std::string()) == "parallel";
        return n;
    };
    std::string err;

    switch (s.step) {
    case 0: {
        st.starterTried = true;
        st.activeWorkspace = AppState::Workspace::Model;
        if (!check("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "width"}, {"expr", "40"}},
            {{"op", "eq_set"}, {"name", "height"}, {"expr", "width * 0.5"}},
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                {"params", {{"length", 60.0}, {"width", 40.0}, {"height", 20.0},
                            {"centered", true}}}}}}}));
        if (!check("build_part", r.ok && !r.aicm_path.empty() && st.loadDocMesh(r.aicm_path, err),
                   {{"error", r.error_message}, {"mesh", err}})) return;
        st.leftPaneTab = AppState::LP_FeatureManager;
        next(40); return;
    }
    case 1:
        if (click(railTab(2))) next(30);
        return;
    case 2:
        if (!check("configurations_is_a_tab", st.leftPaneTab == AppState::LP_Configurations &&
                       inColumn("Add...") && !st.openSettings)) return;
        shoot("configurations"); next(); return;
    case 3:
        st.showEquations = true;
        next(); return;
    case 4:
        if (!check("equations_open_in_the_column", st.leftPaneTab == AppState::LP_FeatureManager &&
                       equationsDocked())) return;
        shoot("equations"); next(); return;
    case 5:
        if (click(toolButton(1))) next();
        return;
    case 6:
        if (!check("equations_pop_out", floating("Equations") && !inColumn("##add_name") &&
                       st.settings.equationsFloat)) return;
        shoot("equations_window"); next(); return;
    case 7:
        if (click(shotItem("Dock", true, "Equations"))) next();
        return;
    case 8:
        if (!check("equations_dock_again", equationsDocked() && !st.settings.equationsFloat)) return;
        next(); return;
    case 9:
        if (clickWorld(0, 0, 10)) next(30);
        return;
    case 10:
        if (st.selection.empty()) {
            if (pipingNow() - s.since > 8.0) check("face_selected", false);
            return;
        }
        st.ribbonDispatch("eval_measure");
        next(40); return;
    case 11:
        if (!check("measure_takes_the_column", measureDocked() && !inColumn("##add_name") &&
                       !floating("Equations"))) return;
        shoot("measure"); next(); return;
    case 12:
        st.ribbonDispatch("chamfer");
        next(30); return;
    case 13:
        if (!check("a_form_comes_first", st.propertyManager->active() && !inColumn("Clear selection") &&
                       !floating("Measure###eval_measure") && !floating("Equations"))) return;
        shoot("form"); next(); return;
    case 14:
        st.propertyManager->cancelEdits(st);
        next(30); return;
    case 15:
        if (st.selection.empty() ? !toolButton(0) : !measureDocked()) {
            if (pipingNow() - s.since > 8.0) check("measure_comes_back", false);
            return;
        }
        if (!check("measure_comes_back", st.evaluateDialogs->openWindowKind() == "measure")) return;
        next(); return;
    case 16:
        if (s.input.key(ImGuiKey_Escape)) next();
        return;
    case 17:
        if (!check("escape_closes_measure", st.evaluateDialogs->openWindowKind().empty() &&
                       equationsDocked())) return;
        next(); return;
    case 18:
        if (click(toolButton(0))) next();
        return;
    case 19:
        if (!check("closing_shows_the_tree", !st.showEquations && !toolButton(0))) return;
        next(); return;
    case 20: {
        const auto line = [](const char* id, float x1, float y1, float x2, float y2) {
            return nlohmann::json{{"id", id}, {"type", "line"}, {"p1", {x1, y1}}, {"p2", {x2, y2}}};
        };
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", {line("e1", -24, -12, 24, -8), line("e2", -20, 8, 22, 14)}},
                            {"constraints", nlohmann::json::array()}}}}}}}));
        const std::string id = r.id_map.is_object() ? r.id_map.value("$0", std::string()) : "";
        if (!check("sketch_starts", r.ok && !id.empty() && st.sketchMode->enterForFeature(st, id),
                   {{"error", r.error_message}})) return;
        next(60); return;
    }
    case 21:
        if (!st.sketchMode->active()) {
            if (pipingNow() - s.since > 10.0) check("sketch_open", false);
            return;
        }
        if (clickWorld(12, -9, 0)) next(20);
        return;
    case 22:
        if (clickWorld(12, 12.57f, 0, true)) next(30);
        return;
    case 23:
        // A wide ribbon has its own relations strip; without room for it they appear here.
        if (ui::sketchRelationsStripShown()) {
            if (!check("wide_ribbon_shows_relations", offers().empty())) return;
            shoot("relations"); s.step = 26; next(); return;
        }
        if (!check("relations_appear_with_the_selection", offers().size() >= 4,
                   {{"offers", offers().size()}})) return;
        shoot("relations"); next(); return;
    case 24: {
        const auto rows = offers();
        if (click(rows.size() > 3 ? rows[3] : nullptr)) next(40);   // Parallel
        return;
    }
    case 25:
        if (!parallels()) {
            if (pipingNow() - s.since > 8.0) check("one_click_adds_a_relation", false);
            return;
        }
        if (!check("one_click_adds_a_relation", parallels() == 1)) return;
        next(); return;
    case 26:
        if (click(toolButton(0))) next();
        return;
    case 27:
        if (!check("the_offer_can_be_closed", offers().empty())) return;
        st.ribbonDispatch("sk_display_relations");
        next(20); return;
    case 28:
        if (!check("relation_list_opens_in_the_column", inColumn("##search"))) return;
        shoot("relation_list"); next(); return;
    case 29:
        st.sketchMode->closeRelationList();
        st.ribbonDispatch("sketch_cancel");
        next(30); return;
    case 30:
        if (st.sketchMode->active()) return;
        st.ribbonDispatch("extrude_boss");
        next(30); return;
    case 31: {
        // Options holds only Merge result, so its checkbox shows below the header without a click.
        const auto* options = shotItem("Options", false, "FeatureManager##LeftPane");
        bool merge = false;
        for (const auto& item : ui::audit::observedItems())
            merge |= options && item["label"] == "##chk" && item["window"] == (*options)["window"] &&
                     item["rect"][1].get<float>() > (*options)["rect"][1].get<float>();
        if (!check("single_checkbox_group_is_open", st.propertyManager->active() && merge)) return;
        shoot("extrude_form"); next(); return;
    }
    case 32:
        s.done = true; return;
    }
}

bool leftColumnEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_leftColumn;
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
        std::printf("[left-column] %s, %zu checks\n", s.failed ? "FAIL" : "PASS", s.checks.size());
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
