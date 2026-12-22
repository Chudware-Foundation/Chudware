#include "scenarios_ux_internal.h"
#include "../core/app_state.h"
#include "cam/cam_internal.h"
#include "cam/cam_panel.h"
#include "ui_audit.h"

#include <imgui_internal.h>

#include <filesystem>
#include <string>
#include <vector>

// The Manufacture workspace, driven with real clicks: a job from the ribbon, the operation, setup,
// cutter and stock editors, undo, output, files and every job dialog (CHU_UXQUALITY_CASE=cam).

namespace scenario_detail {

namespace {

using nlohmann::json;
namespace cam = ui::camui;

struct CamStep {
    const char* name;
    std::function<bool()> act;     // one frame of the gesture; true when it is over
    std::function<bool()> check;   // evaluated once the engine is idle
};

int gesture = 0;   // where a multi-part gesture of the current step is

bool ribbon(const char* cmd) {
    return uxClickItem(cmd, "##RibbonBar", [cmd]() { return uxRibbonItem(cmd); });
}
// A command inside a split button: its caret, then its row.
bool ribbonVariant(const char* parent, const char* cmd) {
    int& phase = gesture;
    if (phase == 0) {
        if (uxClickItem(parent, "##RibbonBar", [parent]() { return uxRibbonDropItem(parent); })) phase = 1;
        return false;
    }
    if (!uxClickItem(cmd, "##Popup_", [cmd]() { return uxRibbonPopupRow(cmd, "##fr"); })) return false;
    phase = 0;
    return true;
}
json detail(const char* key) {
    const auto* op = cam::selectedOp();
    return op && op->detail.contains(key) ? op->detail[key] : json();
}
int opCount() {
    int n = 0;
    for (const auto& s : cam::mirror().setups()) n += (int)s.ops.size();
    return n;
}
double num(const json& v) { return v.is_number() ? v.get<double>() : 0.0; }
bool has(const char* label) { return shotItem(label, true, nullptr) != nullptr; }
bool editorOpen(const char* window) {
    for (const auto& observed : ui::audit::observedWindows())
        if (observed.value("window", std::string()).find(window) != std::string::npos) return true;
    return false;
}

// A dropdown of the editor. Combos are observed by ID only, not by label.
const json* dropdown(const char* label) {
    static json item;
    for (const auto& observed : ui::audit::observedWindows()) {
        const std::string name = observed.value("window", std::string());
        if (name.find("##cam_editor") == std::string::npos) continue;
        ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
        if (window && ui::audit::observedItemById(ImHashStr(label, 0, window->ID), name, item)) return &item;
    }
    return nullptr;
}

bool modalOpen() {
    for (const auto& popup : ImGui::GetCurrentContext()->OpenPopupStack)
        if (popup.Window && (popup.Window->Flags & ImGuiWindowFlags_Modal)) return true;
    return false;
}

// What a step compares against, read when it starts.
json before;

std::vector<CamStep> camSteps(AppState& st) {
    const auto yes = []() { return true; };
    const auto click = [](const char* label) { return [label]() { return uxClick(label); }; };
    // A control of the editor, scrolled to when it is further down.
    const auto edit = [](const char* label) { return [label]() { return uxClick(label, "##cam_editor"); }; };
    const auto drop = [](const char* label) {
        return [label]() { return uxClickItem(label, "##cam_editor", [label]() { return dropdown(label); }); };
    };
    const auto rib = [](const char* cmd) { return [cmd]() { return ribbon(cmd); }; };
    const auto sub = [](const char* parent, const char* cmd) {
        return [parent, cmd]() { return ribbonVariant(parent, cmd); };
    };
    const auto type = [](const char* field, const char* text) {
        return [field, text]() {
            int& phase = gesture;
            if (phase == 0) { phase = uxClick(field, "##cam_editor") ? 1 : 0; return false; }
            ImGui::GetIO().AddInputCharactersUTF8(text);
            return true;
        };
    };
    const auto added = []() { return opCount() > before["ops"].get<int>() && cam::selectedOp(); };
    const auto closed = []() { return !modalOpen(); };
    const auto opened = []() { return modalOpen(); };
    const auto edited = []() { return cam::mirror().revision() > before["revision"].get<int>(); };
    const auto show = [](const char* which) {
        return [which]() { ui::camDebugShowEditor(which); return true; };
    };
    return {
        {"new_job", rib("cam_new_job"), []() { return !cam::docId().empty(); }},
        {"face", rib("cam_op_face"), added},
        {"contour", rib("cam_op_contour"),
         [=]() { return added() && detail("comp_side") == "outside" && num(detail("feed")) >= 0; }},
        {"drill", rib("cam_op_drill"), added},
        {"adaptive3d", sub("cam_op_parallel3d", "cam_op_adaptive3d"), added},
        {"turning_gets_a_lathe", rib("cam_op_turn_rough"),
         [=]() { return added() && cam::selectedSetup()->machine == "lathe"; }},
        // Operation editor: filling feeds and applying must keep everything else.
        {"operation_editor", show("operation"), [=]() { return has("Fill feeds"); }},
        {"fill_feeds", edit("Fill feeds"), yes},
        {"apply_operation", edit("Apply##op"), [=]() {
             return edited() && num(detail("rpm")) > 0 && num(detail("feed")) > 0 &&
                    detail("heights") == before["heights"] && detail("tool_number") == before["tool"];
         }},
        {"undo", rib("cam_undo"), [=]() { return num(detail("rpm")) != num(before["rpm"]); }},
        {"redo", rib("cam_redo"), [=]() { return num(detail("rpm")) > 0; }},
        // Setup editor
        {"setup_editor", show("setup"), [=]() { return has("Delete setup"); }},
        {"apply_setup", edit("Apply##setup"), edited},
        {"templates", drop("##cam_template"), [=]() { return has("Profile finish, 6 mm end mill, climb, one spring pass  (contour2d)"); }},
        {"pick_template", click("Profile finish, 6 mm end mill, climb, one spring pass  (contour2d)"), yes},
        {"add_template", edit("Add##template"), added},
        // Cutter editor
        {"cutter_editor", show("tool"), []() { return editorOpen("##cam_editor_6"); }},
        {"apply_cutter", edit("Apply##tool"), yes},
        {"duplicate_cutter", edit("Duplicate"),
         []() { return (int)cam::mirror().tools().size() == before["tools"].get<int>() + 1; }},
        {"delete_cutter", edit("Delete tool"),
         []() { return (int)cam::mirror().tools().size() == before["tools"].get<int>() - 1; }},
        {"library_editor", show("tool"), []() { return editorOpen("##cam_editor_6"); }},
        {"search_library", edit("Search"), yes},
        {"add_library_cutter", edit("Add"),
         []() { return (int)cam::mirror().tools().size() == before["tools"].get<int>() + 1; }},
        // Stock editor
        {"stock_editor", show("stock"), []() { return editorOpen("##cam_editor_3"); }},
        {"apply_stock", edit("Apply stock"), edited},
        {"stock_name", type("##cam_stock_name", "UX stock"), yes},
        {"save_stock", edit("Save stock"), yes},
        {"saved_stocks", drop("##cam_saved_stock"), [=]() { return has("UX stock"); }},
        {"pick_stock", click("UX stock"), yes},
        {"use_stock", edit("Use"), edited},
        // Output
        {"generate", rib("cam_generate"), []() { return ui::camActiveBackplot() != nullptr; }},
        {"simulate", rib("cam_simulate"), yes},
        {"setup_sheet", rib("cam_setup_sheet"),
         []() { return std::filesystem::exists("CAM Job setup sheet.html"); }},
        // Files
        {"save_job", sub("cam_new_job", "cam_save_job"),
         []() { return !cam::unsaved() && std::filesystem::exists(cam::jobPath()); }},
        {"open_job", [&st]() { ui::camOpenJob(st, cam::jobPath()); return true; },
         []() { return opCount() == before["ops"].get<int>() && cam::docId() != before["doc"] && !cam::unsaved(); }},
        // Replacing a job that has unsaved edits asks first.
        {"edit_reopened_job", rib("cam_op_face"), added},
        {"asks_to_save", sub("cam_extract", "cam_auto_program"), [=]() { return has("Don't save"); }},
        {"cancel_keeps_job", click("Cancel"), [=]() { return closed() && cam::docId() == before["doc"]; }},
        {"asks_again", sub("cam_extract", "cam_auto_program"), [=]() { return has("Don't save"); }},
        // Job dialogs
        {"auto_program_dialog", click("Don't save"), [=]() { return has("Create job"); }},
        {"auto_program", click("Create job"),
         [=]() {
             return closed() && cam::docId() != before["doc"] && opCount() > 0 && !cam::sourceModel().empty();
         }},
        {"nest_dialog", rib("cam_nest"), opened},
        {"nest", click("Nest"), yes},
        {"nested", yes, [=]() { return has("Add cuts to the job"); }},
        {"nest_add", click("Add cuts to the job"),
         [=]() { return closed() && edited() && cam::selectedSetup()->machine == "laser"; }},
        // Sheet metal
        {"sheet_part", [&st]() {
             if (!uxSheetFixture(st, SheetFixture::LinkedBend)) return false;
             st.activeWorkspace = AppState::Workspace::Manufacture;
             st.ribbonTab = AppState::RT_Manufacture;
             return true;
         }, yes},
        {"sheet_dialog", rib("cam_sheet_cut"), opened},
        {"sheet_cut", click("Add cut"), [=]() { return closed() && opCount() > before["ops"].get<int>(); }},
        {"bend_dialog", rib("cam_bend_plan"), opened},
        {"bend_order", click("Work out the order"), yes},
        {"bend_plan", yes, [=]() { return has("Copy as text"); }},
        {"bend_close", click("Close"), closed},
    };
}

}  // namespace

void UxQualityFrame::manufacture() {
    auto& st = app;
    auto& s = shot;
    if (s.step == 6000) {
        if (!uxNewBox(st, "UX CAM block")) return;
        const auto hole = st.docMirror.applyOps(st.worker, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bore"},
                {"params", {{"style", "simple"}, {"standard", "custom"}, {"diameter", 6.0},
                            {"end", "through_all"}, {"positions", json::array({json::array({0, 0})})}}},
                {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}}}));
        std::string error;
        if (!uxCheck("cam_part", hole.ok && st.loadDocMesh(hole.aicm_path, error),
                     {{"status", hole.feature_status}, {"error", error}})) return;
        // Dialog-free saves land in the working directory.
        std::filesystem::current_path(s.dir);
        st.activeWorkspace = AppState::Workspace::Manufacture;
        st.ribbonTab = AppState::RT_Manufacture;
        uxNext(6001, 10);
        return;
    }
    const auto steps = camSteps(st);
    const int at = (s.step - 6001) / 3, phase = (s.step - 6001) % 3;
    if (at >= (int)steps.size()) { uxRegressionDone("cam", 0); return; }
    const CamStep& step = steps[at];
    if (phase == 0) {
        gesture = 0;
        before = {{"ops", opCount()}, {"revision", cam::mirror().revision()}, {"doc", cam::docId()},
                  {"tools", cam::mirror().tools().size()}, {"heights", detail("heights")},
                  {"tool", detail("tool_number")}, {"rpm", detail("rpm")}};
        uxNext(s.step + 1, 0);
    } else if (phase == 1) {
        if (step.act()) uxNext(s.step + 1, 6);
    } else if (!cam::busy() && !st.rpc.busy()) {
        if (!uxCheck(std::string("cam_") + step.name, step.check(),
                     {{"status", cam::status()}, {"before", before}, {"ops", opCount()},
                      {"operation", cam::selectedOp() ? cam::selectedOp()->detail : json()}})) return;
        shoot(std::string("cam_") + (at < 9 ? "0" : "") + std::to_string(at + 1) + "_" + step.name);
        uxNext(s.step + 1);
    }
}

}  // namespace scenario_detail
