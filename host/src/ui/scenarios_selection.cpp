// CHUDWARE_SHOT=selection_actions: the right-click menu, S bar, Measure button and view/workspace
// keys, driven with real mouse and keyboard input over a real part and assembly.
#include "scenarios_internal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "asm_panels.h"
#include "camera_anim.h"
#include "evaluate_dialogs.h"
#include "metrics.h"
#include "property_manager.h"
#include "sketch_mode.h"
#include "ui_audit.h"
#include "viewport_panel.h"

namespace scenario_detail {

static struct SelectionActionsShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, hovered = 0;
    double started = 0, since = 0;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_selectionActions;

void selectionActionsTick(AppState& st) {
    auto& s = g_selectionActions;
    using WS = AppState::Workspace;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "selection_actions") == 0;
        if (!s.want) return;
        s.dir = "scratch/selection_actions_shots";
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
    if (pipingNow() - s.started > 90.0) {
        check("timeout", false, {{"hover", int(st.hover.kind)}, {"yaw", st.yaw}, {"pitch", st.pitch}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto next = [&](int settle = 12) { ++s.step; s.settle = settle; s.since = pipingNow(); };
    const auto shoot = [&](const char* name) { s.capture = s.dir + "/" + name + ".png"; };
    const auto row = [](const char* label) { return shotItem(label, true, "##Popup_"); };
    // Holds a modifier across the key press, as a hand does.
    const auto chord = [&](ImGuiKey mod, ImGuiKey side, ImGuiKey key) {
        auto& io = ImGui::GetIO();
        io.AddKeyEvent(mod, s.input.phase < 2);
        io.AddKeyEvent(side, s.input.phase < 2);
        return s.input.key(key);
    };
    const auto ctrl = [&](ImGuiKey key) { return chord(ImGuiMod_Ctrl, ImGuiKey_LeftCtrl, key); };
    const auto alt = [&](ImGuiKey key) { return chord(ImGuiMod_Alt, ImGuiKey_LeftAlt, key); };
    // Rest on a model point until the pick finds it, then right-click there.
    const auto rightClickModel = [&](const std::array<float, 3>& world, render::PickKind kind) {
        if (s.input.phase == 0) {
            if (ui::cameraAnimating()) return false;
            if (st.yaw != 35 || st.pitch != 28) {
                st.yaw = 35; st.pitch = 28;
                s.hovered = 0;
                return false;
            }
            ImVec2 at;
            if (!sceneShotPoint(st, world.data(), at)) return false;
            ImGui::GetIO().AddMousePosEvent(at.x, at.y);
            // A pick lags the pointer, so an earlier one may still be showing.
            const bool found = st.hover.valid() && st.hover.kind == kind;
            s.hovered = found ? s.hovered + 1 : 0;
            if (s.hovered < 10) return false;
            s.hovered = 0;
            s.input.point = at;
        }
        return s.input.click(s.input.point, false, 1);
    };
    const auto clickRow = [&](const char* label) {
        if (s.input.phase) return s.input.click(s.input.point);
        const auto* item = row(label);
        return item && s.input.click(shotPoint(*item));
    };
    // A click on the empty view beside a menu closes it.
    const auto closeMenu = [&]() {
        ImVec2 lo, hi;
        ui::viewportClearRect(lo, hi);
        return s.input.click(ImVec2(lo.x + ui::metrics::px(60), hi.y - ui::metrics::px(200)));
    };
    const auto apply = [&](const nlohmann::json& ops, const char* name) {
        std::string err;
        const auto r = st.docMirror.applyOps(st.worker, ops);
        return check(name, r.ok && !r.aicm_path.empty() && st.loadDocMesh(r.aicm_path, err),
                     {{"error", r.error_message}, {"mesh", err}});
    };
    const auto shownBodies = [&]() {
        return std::count(st.bodyVisible.begin(), st.bodyVisible.end(), uint8_t(1));
    };
    static const std::string part =
        (std::filesystem::absolute("scratch/selection_actions_shots") / "block.step+").string();
    std::string err;

    switch (s.step) {
    // A 60 x 40 x 20 block with a round post: flat faces, a curved face and edges.
    case 0:
        st.starterTried = true;
        st.activeWorkspace = WS::Model;
        if (!check("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        if (!apply(nlohmann::json::array({
                {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                    {"params", {{"length", 60.0}, {"width", 40.0}, {"height", 20.0},
                                {"centered", true}}}}}},
                {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Post"},
                    {"params", {{"radius", 8.0}, {"height", 60.0}, {"centered", true}}}}}}}),
                   "build_part")) return;
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        next(30); return;
    case 1:
        if (rightClickModel({20, -12, 10}, render::PickKind::Face)) next();
        return;
    case 2:
        // The pick resolves off the UI thread, so Sketch may be waiting for a moment.
        if (!row("Sketch") || !row("Sketch")->value("enabled", false)) {
            if (pipingNow() - s.since > 10.0) check("face_sketch_enabled", false);
            return;
        }
        if (!check("flat_face_actions", row("Extrude") && row("Normal To") && row("Measure") && row("View") &&
                       !row("Fillet") && !row("View Orientation"))) return;
        shoot("face_menu"); next(); return;
    case 3:
        if (clickRow("Sketch")) next(20);
        return;
    case 4:
        if (!check("sketch_starts_on_the_face", st.sketchMode->active() && !st.sketchPlanePickActive))
            return;
        next(); return;
    case 5:
        if (ctrl(ImGuiKey_5)) next();
        return;
    case 6: {
        if (!check("ctrl_digit_in_a_sketch_keeps_the_workspace",
                   st.activeWorkspace == WS::Model && st.sketchMode->active())) return;
        ImVec2 lo, hi;
        ui::viewportClearRect(lo, hi);
        s.input.point = ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
        ImGui::GetIO().AddMousePosEvent(s.input.point.x, s.input.point.y);
        next(); return;
    }
    case 7:
        if (s.input.key(ImGuiKey_S)) next();
        return;
    case 8:
        shoot("sketch_s_bar"); next(); return;
    case 9:
        if (s.input.key(ImGuiKey_Escape)) next();
        return;
    case 10:
        st.ribbonDispatch("sketch_cancel");
        next(30); return;
    case 11:
        if (st.sketchMode->active()) {
            if (pipingNow() - s.since > 10.0) check("sketch_cancelled", false);
            return;
        }
        st.selection.clear();
        next(30); return;
    case 12:
        if (rightClickModel({4.6f, -6.55f, 22}, render::PickKind::Face)) next(40);
        return;
    case 13:
        if (st.selection.empty() || st.selection.items().back().pending_resolve) return;
        if (!check("curved_face_actions", !row("Sketch") && !row("Extrude") && row("Normal To") &&
                       row("Measure")))
            return;
        shoot("curved_face_menu"); next(); return;
    case 14:
        if (closeMenu()) next();
        return;
    case 15:
        if (rightClickModel({10, -20, 10}, render::PickKind::Edge)) next();
        return;
    case 16:
        if (!row("Fillet") || !row("Fillet")->value("enabled", false)) {
            if (pipingNow() - s.since > 10.0) check("edge_fillet_enabled", false);
            return;
        }
        if (!check("edge_actions", row("Chamfer") && row("Measure") && !row("Sketch") &&
                                       !row("Normal To"))) return;
        shoot("edge_menu"); next(); return;
    case 17:
        if (clickRow("Fillet")) next(20);
        return;
    case 18:
        // The picked edge fills the form's first list, shown as a removable chip.
        if (!check("fillet_form_opens", st.propertyManager->active())) return;
        shoot("fillet_form"); next(); return;
    case 19:
        st.propertyManager->cancelEdits(st);
        st.selection.clear();
        next(30); return;
    // Extrude uses the picked face itself as its profile, for a boss and for a cut.
    case 20:
        if (rightClickModel({10, -20, 0}, render::PickKind::Face)) next();
        return;
    case 21:
        if (!s.input.phase && (!row("Extrude") || !row("Extrude")->value("enabled", false))) {
            if (pipingNow() - s.since > 10.0) check("face_extrude_enabled", false);
            return;
        }
        if (clickRow("Extrude")) next(20);
        return;
    case 22:
    case 25: {
        const auto& pm = *st.propertyManager;
        if ((pm.previewPending() || !pm.hasPreviewTarget()) && pm.previewError().empty() &&
            pipingNow() - s.since < 15.0) return;
        const auto picks = pm.profilePicks();
        const bool cut = s.step == 25;
        float front = 0;  // the front face starts at y = -20 and moves by the 10 mm depth
        for (const auto& face : st.faceBBoxCache) front = std::min(front, face.second[1]);
        if (!check(cut ? "extrude_cut_previews_into_the_body" : "extrude_boss_previews_off_the_face",
                   pm.activeFormType() == "extrude" && pm.hasPreviewTarget() &&
                       pm.previewError().empty() && picks.size() == 1 &&
                       picks.front().value("kind", std::string()) == "face" &&
                       std::abs(front - (cut ? -10.0f : -30.0f)) < 0.01f,
                   {{"error", pm.previewError()}, {"form", pm.activeFormType()},
                    {"picks", picks}, {"front", front}})) return;
        next(30); return;
    }
    case 23:
        shoot("extrude_boss_form"); next(); return;
    case 24: {
        const auto* item = shotItem("Cut", true);
        if (s.input.phase ? s.input.click(s.input.point) : item && s.input.click(shotPoint(*item)))
            next(20);
        return;
    }
    case 26:
        shoot("extrude_cut_form"); next(); return;
    case 27: {
        const auto* ok = shotItem("##pm_ok", true);
        if (s.input.phase ? s.input.click(s.input.point) : ok && s.input.click(shotPoint(*ok))) next();
        return;
    }
    case 28: {
        if (st.propertyManager->active() && pipingNow() - s.since < 15.0) return;
        const auto& status = st.docMirror.featureStatus();
        if (!check("extrude_from_a_face_builds",
                   !st.propertyManager->active() && status.is_array() && status.size() == 3 &&
                       status.back().value("ok", false),
                   {{"status", status}})) return;
        next(); return;
    }
    case 29: {
        const auto undone = st.docMirror.undo(st.worker);
        if (!check("undo_extrude", undone.ok && st.loadDocMesh(undone.aicm_path, err),
                   {{"error", undone.error_message}, {"mesh", err}})) return;
        st.selection.clear();
        next(30); return;
    }
    // One flat View list replaces three submenus.
    case 30:
        if (rightClickModel({20, -12, 10}, render::PickKind::Face)) next();
        return;
    case 31:
        if (clickRow("View")) next();
        return;
    case 32:
        if (!check("view_list_is_flat", shotItem("Isometric", true, "##Menu_") &&
                       shotItem("Wireframe", true, "##Menu_") &&
                       shotItem("Origin Triad", true, "##Menu_"))) return;
        shoot("view_menu"); next(); return;
    case 33:
        if (closeMenu()) next();
        return;
    case 34:
        if (!check("click_beside_closes_the_menu",
                   !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup))) return;
        next(); return;
    case 35: {
        // The heads-up buttons share one label; Measure is the rightmost.
        if (s.input.phase) { if (s.input.click(s.input.point)) next(); return; }
        ImVec2 at(-1, 0);
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", std::string()) == "##hb" && item.value("visible", false) &&
                shotPoint(item).x > at.x) at = shotPoint(item);
        if (at.x < 0) { check("heads_up_measure_button", false); return; }
        s.input.click(at); return;
    }
    case 36:
        if (!check("measure_button_opens_measure",
                   st.evaluateDialogs->openWindowKind() == "measure")) return;
        shoot("measure_button"); next(); return;
    // Ctrl+digit turns a 3D view and never leaves Model; elsewhere it switches workspace.
    // Alt+digit does nothing.
    case 37:
        if (ctrl(ImGuiKey_5)) next(60);
        return;
    case 38:
        if (!check("ctrl_5_is_top_view", st.activeWorkspace == WS::Model && st.pitch > 85.0f,
                   {{"pitch", st.pitch}, {"workspace", int(st.activeWorkspace)}})) return;
        next(); return;
    case 39:
        if (alt(ImGuiKey_4)) next();
        return;
    case 40:
        if (!check("alt_4_stays_in_model", st.activeWorkspace == WS::Model)) return;
        st.activeWorkspace = WS::Electronics;
        next(); return;
    case 41:
        if (ctrl(ImGuiKey_6)) next();
        return;
    case 42:
        if (!check("ctrl_6_without_a_3d_view_opens_plm", st.activeWorkspace == WS::PLM)) return;
        next(); return;
    case 43:
        st.shotWorkspacePin = -1;  // captures otherwise hold the last workspace but Model
        if (ctrl(ImGuiKey_1)) next(30);
        return;
    case 44: {
        if (!check("ctrl_1_without_a_3d_view_opens_model", st.activeWorkspace == WS::Model,
                   {{"workspace", int(st.activeWorkspace)}, {"typing", ImGui::GetIO().WantTextInput},
                    {"last_step_took", pipingNow() - s.since}})) return;
        nlohmann::json saved;
        if (!check("save_part", st.worker.call("doc_save",
                       {{"doc_id", st.docMirror.docId()}, {"path", part}}, saved, err, 60000) &&
                       !saved.contains("code"), {{"error", err}})) return;
        if (!check("new_assembly", st.docMirror.newAssembly(st.worker, err), {{"error", err}})) return;
        st.clearViewportForNewDoc();
        st.addDocTab(true);
        if (!apply(nlohmann::json::array({
                {{"op", "asm_insert_component"}, {"source", {{"path", part}}}, {"name", "Base"},
                 {"fixed", true}},
                {{"op", "asm_insert_component"}, {"source", {{"path", part}}}, {"name", "Cover"},
                 {"transform", {1, 0, 0, 80, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}}}),
                   "build_assembly")) return;
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        next(30); return;
    }
    case 45:
    case 49:
        if (rightClickModel({100, -12, 10}, render::PickKind::Face)) next();
        return;
    case 46:
        if (!check("component_actions", row("Mate") && row("Isolate") && row("Hide Component") &&
                       !row("Edit Mates") && !row("Sketch"))) return;
        shoot("component_menu"); next(); return;
    case 47:
        if (clickRow("Isolate")) next();
        return;
    case 48:
        if (!check("isolate_leaves_one_component", shownBodies() == 1,
                   {{"visible", shownBodies()}})) return;
        shoot("component_isolated"); next(); return;
    case 50:
        if (clickRow("Exit Isolate")) next();
        return;
    case 51:
        if (!check("exit_isolate_shows_all", shownBodies() == 2, {{"visible", shownBodies()}})) return;
        next(); return;
    case 52:
        if (s.input.key(ImGuiKey_S)) next();
        return;
    case 53:
        shoot("assembly_s_bar"); next(); return;
    case 54:
        if (s.input.key(ImGuiKey_Escape)) next();
        return;
    case 55:
        if (rightClickModel({100, -12, 10}, render::PickKind::Face)) next();
        return;
    case 56:
        if (clickRow("Mate")) next();
        return;
    case 57:
        if (!check("mate_opens_the_mate_form", st.asmPanels->mateFormActive())) return;
        s.done = true; return;
    }
}

bool selectionActionsEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_selectionActions;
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
        std::printf("[selection-actions] %s, %zu checks\n", s.failed ? "FAIL" : "PASS",
                    s.checks.size());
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
