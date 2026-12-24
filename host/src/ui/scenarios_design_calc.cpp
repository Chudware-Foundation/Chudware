// CHUDWARE_SHOT=design_calc: the Design Calculators window, opened from its ribbon command and driven
// with real mouse and keyboard input against the real engine. CHUDWARE_SHOT=contact_joints: bolts and
// welds in a Contact study.
#include "scenarios_internal.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "sim_manager.h"
#include "ui_audit.h"

namespace scenario_detail {

static struct DesignCalcShot {
    bool init = false, want = false, done = false, failed = false;
    bool joints = false;
    int step = 0, settle = 0, hovered = 0, runSeen = 0;
    double started = 0, since = 0;
    std::string dir, capture;
    nlohmann::json one;  // CHUDWARE_CALC_CASE: {"name", "find", "set": [["input key", "text or choice"], ...]}
    nlohmann::json item;
    size_t field = 0;
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_designCalc;

// CHUDWARE_SHOT=contact_joints: two drilled plates bolted together, then a rib welded to a plate.
// Holes, seams and faces are clicked in the view; the engine solves both studies, and the bolted
// one again without its load.
static void contactJointsTick(AppState& st) {
    auto& s = g_designCalc;
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    const auto check = [&](const std::string& name, bool ok, nlohmann::json evidence = {}) {
        s.checks.push_back({{"name", name}, {"ok", ok}, {"step", s.step}, {"evidence", evidence}});
        if (!ok) {
            s.checks.back()["items"] = ui::audit::observedItems();
            s.capture = s.dir + "/failed.png";
            s.failed = s.done = true;
        }
        return ok;
    };
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto next = [&](int settle = 15) { ++s.step; s.settle = settle; s.since = pipingNow(); };
    // The step's own limit. A solve gets longer: this checks the result, not the speed of a busy machine.
    if (s.since > 0 && pipingNow() - s.since > (s.step % 20 == 16 ? 900.0 : 45.0)) {
        check("timeout", false, {{"hover", int(st.hover.kind)}, {"status", st.status}});
        return;
    }
    const bool tightened = s.step >= 55, weld = s.step >= 20 && !tightened;
    const std::string shot = weld ? "welded" : tightened ? "tightened" : "bolted";
    const auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
    const auto box = [&](const char* name, double l, double w, double h, double z, bool merge) {
        return nlohmann::json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", name},
            {"at", {0.0, 0.0, z}}, {"centered", true}, {"merge", merge},
            {"params", {{"length", dim(l)}, {"width", dim(w)}, {"height", dim(h)}}}}}};
    };
    // A cut goes through the newest body only, so each plate is drilled after it is made.
    const auto drill = [&](const char* name, double x) {
        return nlohmann::json{{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", name},
            {"at", {x, 0.0, 0.0}}, {"centered", true}, {"mode", "cut"},
            {"params", {{"radius", dim(4.5)}, {"height", dim(80.0)}}}}}};
    };
    // Rests on a model point until the pick finds it, then clicks. None takes a hole's wall or its rim.
    const auto clickModel = [&](std::array<float, 3> world, render::PickKind kind, float yaw) {
        if (s.input.phase == 0) {
            if (st.rpc.interactionBusy()) return false;
            if (st.yaw != yaw || st.pitch != 28) { st.yaw = yaw; st.pitch = 28; s.hovered = 0; return false; }
            ImVec2 at;
            if (!sceneShotPoint(st, world.data(), at)) return false;
            ImGui::GetIO().AddMousePosEvent(at.x, at.y);
            s.hovered = st.hover.valid() && (st.hover.kind == kind || kind == render::PickKind::None) ? s.hovered + 1 : 0;
            if (s.hovered < 12) return false;
            s.hovered = 0;
            s.input.point = at;
        }
        return s.input.click(s.input.point);
    };
    const auto clickItem = [&](const char* label) {
        if (s.input.phase) return s.input.click(s.input.point);
        const auto* item = shotItem(label);
        if (!item) shotScrollTo(label);
        return item && s.input.click(shotPoint(*item));
    };
    // The results' cards carry no control to look for, so this goes by distance.
    const auto scrolledTo = [&](float y) {
        for (const auto& w : ui::audit::observedWindows())
            if (w["window"].get_ref<const std::string&>().find("SimulationManager") != std::string::npos &&
                w.value("scroll_y", 0.0f) >= y) return true;
        if (pipingNow() - s.since > 60.0) return true;  // a busy machine draws a few frames a second
        shotScrollTo("Joint results", nullptr, true);
        return false;
    };
    const auto setup = [&] { return st.simManager->activeStudyDefinition(); };
    const auto count = [&](const char* key) {
        const auto study = setup();
        return study.contains(key) && study[key].is_array() ? study[key].size() : std::size_t(0);
    };
    std::string err;

    switch (s.step) {
    case 0:
    case 20: {
        if (!check(shot + "_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        const auto r = st.docMirror.applyOps(st.worker, weld
            ? nlohmann::json::array({box("Plate", 100, 70, 8, 4, true), box("Rib", 60, 8, 40, 28, false)})
            : nlohmann::json::array({box("Lower plate", 110, 80, 12, 6, true),
                                     drill("Lower hole 1", -30), drill("Lower hole 2", 30),
                                     box("Upper plate", 110, 40, 10, 17, false),
                                     drill("Upper hole 1", -30), drill("Upper hole 2", 30)}));
        if (!check(shot + "_model", r.ok && !r.aicm_path.empty() && st.loadDocMesh(r.aicm_path, err),
                   {{"error", r.error_message}, {"mesh", err}})) return;
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation;
        st.showRibbon = st.showSimulationTools = true;
        st.settings.copilotCollapsed = true;
        st.ribbonTab = kSaTabStatic;
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        next(60); return;
    }
    case 1:
    case 21:
        if (!st.simManager || st.rpc.interactionBusy()) return;
        st.simManager->handleCommand(st, "sim_new_contact");
        next(60); return;
    case 2:
    case 22:
        if (st.simManager->activeStudyId().empty() || st.rpc.interactionBusy()) return;
        st.simManager->configureActive(st, 0.35f, weld ? "alu_6061" : "steel_1018");
        next(60); return;
    case 3:
    case 23:
        if (clickItem(weld ? "Weld" : "Bolt")) next();
        return;
    case 4:
        if (clickModel({30.0f, 4.45f, 20.0f}, render::PickKind::None, 35)) next(60);
        return;
    case 24:
        if (clickModel({0.0f, -4.0f, 8.0f}, render::PickKind::Edge, 35)) next(60);
        return;
    case 5:
        // One click finds the bolt and its twin in the other hole.
        if (count("bolts") == 0 || st.rpc.interactionBusy()) return;
        if (!check("bolts_from_one_click", count("bolts") == 2 && setup()["bolts"][0]["size"] == "M8", setup())) return;
        s.capture = s.dir + "/bolted_picked.png";
        next(); return;
    case 25:
        if (count("welds") == 0 || st.rpc.interactionBusy()) return;
        if (!check("weld_from_click", count("welds") == 1 && setup()["welds"][0]["type"] == "fillet", setup())) return;
        next(); return;
    case 6:
        if (clickModel({30.0f, 4.45f, 20.0f}, render::PickKind::None, 35)) next(60);
        return;
    case 26:
        if (clickModel({0.0f, 4.0f, 8.0f}, render::PickKind::Edge, 215)) next(60);
        return;
    case 7:
        // Clicking the same hole removes only its own bolt.
        if (count("bolts") == 2 || st.rpc.interactionBusy()) return;
        if (!check("click_again_removes", count("bolts") == 1, setup())) return;
        next(); return;
    case 27:
        if (count("welds") == 1 || st.rpc.interactionBusy()) return;
        if (!check("second_weld", count("welds") == 2, setup())) return;
        s.capture = s.dir + "/welded_picked.png";
        next(); return;
    case 8:
        if (clickModel({30.0f, 4.45f, 20.0f}, render::PickKind::None, 35)) next(60);
        return;
    case 28: next(); return;
    case 9:
        if (count("bolts") == 1 || st.rpc.interactionBusy()) return;
        if (!check("bolt_back", count("bolts") == 2, setup())) return;
        next(); return;
    case 29: next(); return;
    case 10:
    case 30:
        if (clickItem("Fixture")) next();
        return;
    case 11:
        if (clickModel({0.0f, -40.0f, 6.0f}, render::PickKind::Face, 35)) next(60);
        return;
    case 31:
        // Off the middle, where the label of the contact stands.
        if (clickModel({-40.0f, -35.0f, 4.0f}, render::PickKind::Face, 35)) next(60);
        return;
    case 12:
        if (clickModel({0.0f, 40.0f, 6.0f}, render::PickKind::Face, 215)) next(60);
        return;
    case 32:
        if (clickModel({40.0f, 35.0f, 4.0f}, render::PickKind::Face, 215)) next(60);
        return;
    case 13:
    case 33:
        if (clickItem("Force")) next();
        return;
    case 14:
        if (clickModel({0.0f, 0.0f, 22.0f}, render::PickKind::Face, 35)) next(60);
        return;
    case 34:
        if (clickModel({0.0f, 0.0f, 48.0f}, render::PickKind::Face, 35)) next(60);
        return;
    case 15:
    case 35: {
        if (count("loads") == 0 || st.rpc.interactionBusy()) return;
        if (!check(shot + "_fixtures", count("fixtures") == 2, setup())) return;
        auto study = setup();
        study["loads"][0]["vec"] = weld ? nlohmann::json{0.0, 900.0, 0.0} : nlohmann::json{0.0, 0.0, 5000.0};
        if (!check(shot + "_load", st.simManager->configureActiveStudy(st, study, err), {{"error", err}})) return;
        st.simManager->handleCommand(st, "sim_contact_options");
        next(60); s.capture = s.dir + "/" + shot + "_setup.png";
        return;
    }
    case 55: {  // after 19: the same joint, only tightened
        auto study = setup();
        study["loads"] = nlohmann::json::array();
        study["mesh_order"] = 1;  // quicker; the stresses were looked at above
        if (!check("load_removed", st.simManager->configureActiveStudy(st, study, err) && count("loads") == 0, {{"error", err}})) return;
        next(60); return;
    }
    case 16:
    case 36:
    case 56: {
        const bool running = st.simManager->runUi().running;
        if (s.runSeen == 0) {
            if (st.rpc.interactionBusy()) return;
            st.simManager->handleCommand(st, "sim_run");
            s.runSeen = 1;
            s.settle = 30;
            return;
        }
        if (running) { s.runSeen = 2; return; }
        const auto result = st.simManager->activeStudyResult();
        const char* key = weld ? "welds" : "bolts";
        if (!result.is_object() || !result.contains(key)) {
            if (s.runSeen == 2 && !st.rpc.interactionBusy())
                check(shot + "_solved", false, {{"status", st.status}, {"result", result}});
            return;
        }
        s.runSeen = 0;
        if (!check(shot + "_solved", result[key].contains("verdict") && result[key][key].size() == 2, result[key]))
            return;
        if (tightened) {
            for (const auto& bolt : result[key][key])
                if (!check("no_force_added", std::abs(bolt.value("added_by_load_n", 1e9)) < 1e-6, bolt)) return;
            s.step = 19;
        }
        next(90); return;
    }
    case 17:
    case 37:
        s.capture = s.dir + "/" + shot + "_results.png";
        next(); return;
    case 18:
    case 38:
        // On to the card under the main numbers, then to its end. The welds' stands lower, under a warning.
        if (scrolledTo(weld ? 510.0f : 300.0f)) { s.capture = s.dir + "/" + shot + "_tables.png"; next(); }
        return;
    case 19:
    case 39:
        if (scrolledTo(weld ? 740.0f : 560.0f)) {
            s.capture = s.dir + "/" + shot + "_notes.png";
            if (!weld) s.step = 54;
            next();
        }
        return;
    case 40: s.done = true; return;
    }
}

void designCalcTick(AppState& st) {
    auto& s = g_designCalc;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.joints = mode && std::strcmp(mode, "contact_joints") == 0;
        s.want = st.shot && mode && (s.joints || std::strcmp(mode, "design_calc") == 0);
        if (!s.want) return;
        s.dir = s.joints ? "scratch/contact_joints_shots" : "scratch/design_calc_shots";
        std::filesystem::create_directories(s.dir);
        s.started = pipingNow();
        if (const char* one = std::getenv("CHUDWARE_CALC_CASE")) s.one = nlohmann::json::parse(one, nullptr, false);
    }
    if (s.joints) return contactJointsTick(st);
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
