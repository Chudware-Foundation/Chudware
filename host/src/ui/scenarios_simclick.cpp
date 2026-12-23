#include "scenarios_internal.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../app_commands.h"
#include "../renderer.h"
#include "ecad/ecad_mirror.h"
#include "ecad/ecad_panel.h"
#include "sim_manager.h"
#include "ui_audit.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace scenario_detail {

// ---------- click-to-apply scenario (CHUDWARE_SHOT=simclick) ----------
// Sets up the piping, motion, EM, circuit, firmware and hydraulic simulations the way a person
// does: a real click on a tool, then real clicks on what it applies to, each checked against the
// stored setup. Each step runs every frame until it returns true.
struct SimClickShot {
    bool init = false, want = false, done = false, failed = false, built = false;
    std::size_t step = 0;
    int settle = 0;
    double stepStart = 0.0;
    std::string dir, capture, queued;
    std::string window;               // the card the last pressed control is in
    ImVec2 seenAt;                    // where the control was last frame: a scrolling form is not clicked
    nlohmann::json report;
    SceneShotInput input;
    std::vector<std::pair<const char*, std::function<bool(AppState&)>>> steps;
    std::array<std::string, 2> ids;   // what a stage has to find again in a later step
};
static SimClickShot g_simClick;

static void simClickFail(const std::string& detail) {
    auto& C = g_simClick;
    const char* name = C.step < C.steps.size() ? C.steps[C.step].first : "end";
    std::printf("simclick: FAILED [%s] %s\n", name, detail.c_str());
    std::fflush(stdout);
    C.report["ok"] = false;
    C.report["failure"] = {{"step", name}, {"detail", detail}};
    C.report["items_at_failure"] = ui::audit::observedItems();
    C.failed = C.done = true;
    C.queued.clear();
    C.capture = C.dir + "/simclick_FAILED.png";
    ImGui::GetIO().AddMouseButtonEvent(0, false);
}

static bool simClickCheck(bool ok, const nlohmann::json& evidence) {
    auto& C = g_simClick;
    C.report["checks"].push_back({{"name", C.steps[C.step].first}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) simClickFail(evidence.dump());
    return ok;
}

// Clicks a control of the Simulation pane by its label, scrolling to it first.
static bool simClickPress(const char* label) {
    auto& C = g_simClick;
    if (C.input.phase > 0) return C.input.click(C.input.point);
    const auto* item = shotItem(label);
    if (!item) { shotScrollTo(label); return false; }
    if (!item->value("enabled", true)) return false;
    C.window = item->value("window", std::string());
    const ImVec2 at = shotPoint(*item);
    if (at.x != C.seenAt.x || at.y != C.seenAt.y) { C.seenAt = at; return false; }
    return C.input.click(at);
}

// Drags one control onto another; both have to fit in the pane together.
static bool simClickDrag(const char* from, const char* to) {
    auto& C = g_simClick;
    auto& in = C.input;
    auto& io = ImGui::GetIO();
    if (in.phase == 0) {
        for (const char* label : {to, from})
            if (!shotItem(label)) { shotScrollTo(label); return false; }
        in.point = shotPoint(*shotItem(from));
    }
    const auto* target = shotItem(to);
    if (in.phase >= 4 && !target) { simClickFail("the drop target left the pane"); return false; }
    const ImVec2 end = target ? shotPoint(*target) : in.point;
    const float t = std::clamp((in.phase - 3) / 8.0f, 0.0f, 1.0f);
    io.AddMousePosEvent(in.point.x + (end.x - in.point.x) * t, in.point.y + (end.y - in.point.y) * t);
    if (in.phase == 2) io.AddMouseButtonEvent(0, true);
    if (in.phase == 14) io.AddMouseButtonEvent(0, false);
    if (++in.phase < 18) return false;
    in.phase = 0;
    return true;
}

// Clicks a list row of the card the last pressed control is in; a row's name is drawn, not an id.
static bool simClickRow(int index) {
    auto& C = g_simClick;
    if (C.input.phase > 0) return C.input.click(C.input.point);
    for (const auto& item : ui::audit::observedItems())
        if (item.value("native_label", std::string()) == "##kit_rowhit" && item.value("window", std::string()) == C.window &&
            item.value("enabled", true) && index-- == 0) {
            if (item.value("visible", false)) return C.input.click(shotPoint(item));
            shotScrollTo("##kit_rowhit", nullptr, false, &item);
            return false;
        }
    shotScrollTo("list row");  // not submitted yet: scan the form for it
    return false;
}

static bool simClickWorld(AppState& st, const std::array<float, 3>& world) {
    auto& C = g_simClick;
    ImVec2 p;
    if (!sceneShotPoint(st, world.data(), p)) { simClickFail("the world point is outside the clear viewport"); return false; }
    return C.input.click(p);
}

static bool simClickShoot(const char* name) {
    auto& C = g_simClick;
    C.queued = C.dir + "/" + name;
    C.settle = 16;
    return true;
}

// A 60 x 40 x 10 ground block and an arm on a distance joint above it; "" on success.
static std::string simClickMotionAssembly(AppState& st, const std::string& dir) {
    const auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
    std::string err;
    const auto part = [&](const char* name, double l, double w, double h, const std::string& path) {
        nlohmann::json made, r;
        if (!st.worker.call("doc_new", {{"kind", "part"}, {"name", name}}, made, err)) return false;
        const std::string id = made.value("doc_id", std::string());
        const auto box = nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", name}, {"suppressed", false}, {"refs", nlohmann::json::object()},
            {"params", {{"length", dim(l)}, {"width", dim(w)}, {"height", dim(h)}, {"centered", true}}}}}}});
        return st.worker.call("doc_apply_ops", {{"doc_id", id}, {"base_revision", made.value("revision", 0)}, {"ops", box}}, r, err) &&
               st.worker.call("doc_save", {{"doc_id", id}, {"path", path}}, r, err) &&
               st.worker.call("doc_close", {{"doc_id", id}}, r, err);
    };
    const std::string ground = dir + "/simclick_ground.step+", arm = dir + "/simclick_arm.step+";
    if (!part("Ground", 60, 40, 10, ground) || !part("Arm", 10, 10, 50, arm)) return "parts: " + err;
    if (!st.docMirror.newAssembly(st.worker, err)) return "assembly: " + err;
    st.clearViewportForNewDoc();
    st.addDocTab(/*isAssembly=*/true);
    auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", ground}}}, {"name", "Ground"}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", arm}}}, {"name", "Arm"}, {"fixed", false},
         {"transform", {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 60, 0, 0, 0, 1}}}}));
    g_simClick.ids = {r.id_map.value("$0", std::string()), r.id_map.value("$1", std::string())};
    if (!r.ok) return "components: " + r.error_message;
    const auto face = [](const std::string& component, double z) {
        return nlohmann::json{{"component", component},
                              {"selector", {{"kind", "face"}, {"centroid", {0.0, 0.0, z}}}}};
    };
    r = st.docMirror.applyOps(st.worker, nlohmann::json::array({{{"op", "asm_add_mate"}, {"mate", {
        {"type", "distance"}, {"value", dim(60.0)}, {"align", "aligned"}, {"suppressed", false},
        {"refs", nlohmann::json::array({face(g_simClick.ids[0], 5.0), face(g_simClick.ids[1], 25.0)})}}}}}));
    if (!r.ok) return "joint: " + r.error_message;
    if (!r.aicm_path.empty() && !st.loadDocMesh(r.aicm_path, err)) return "mesh: " + err;
    return {};
}

static void simClickBuild(SimClickShot& C) {
    using json = nlohmann::json;
    using Piping = ui::PipingPanel;
    static const std::array<float, 3> a{-300, -150, 0}, b{300, -150, 0}, c{300, 250, 0};
    const auto step = [&](const char* name, std::function<bool(AppState&)> run) {
        C.steps.emplace_back(name, std::move(run));
    };
    const auto press = [&](const char* name, const char* label) {
        step(name, [label](AppState&) { return simClickPress(label); });
    };
    const auto world = [&](const char* name, std::array<float, 3> at) {
        step(name, [at](AppState& st) { return simClickWorld(st, at); });
    };
    const auto shoot = [&](const char* name, const char* file) {
        step(name, [file](AppState&) { return simClickShoot(file); });
    };
    const auto pipe = [](AppState& st) -> Piping& { return st.simManager->piping(); };
    const auto pipeIdle = [pipe](AppState& st) {
        return !pipe(st).busy() && !pipe(st).editPending();
    };
    // The one condition stored on Run 1's start / end, or null.
    const auto condition = [pipe](AppState& st, int end) {
        json found;
        int count = 0;
        for (const auto& row : pipe(st).setupDefinition(Piping::Form::Solve).value("boundary", json::array()))
            if (row.value("end", std::string()) == (end ? "end" : "start")) { found = row; ++count; }
        return count == 1 ? found : json();
    };

    // ---- piping: conditions on run ends, in 3D and in the list ----
    step("part", [](AppState& st) {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { simClickFail(err); return false; }
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        st.yaw = 35; st.pitch = 35; st.zoom = 0.05f;
        st.pan[0] = 0; st.pan[1] = -50; st.pan[2] = 100;
        st.renderer->setOrthographic(true);
        st.planesUserToggled = st.axesUserToggled = st.originUserToggled = true;
        for (auto& p : st.showPlane) p = false;
        for (const char* id : {"axis.x", "axis.y", "axis.z", "point.origin"}) st.hiddenFeatures.insert(id);
        return true;
    });
    step("piping_open", [](AppState& st) {
        if (!st.simManager) return false;
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation;
        st.showSimulationTools = st.showRibbon = true;
        st.simManager->handleCommand(st, "sim_piping_new");
        return true;
    });
    step("piping_run", [=](AppState& st) {
        if (!pipeIdle(st)) return false;
        json op = pipe(st).newRunSpec();
        op["op"] = "add_run";
        op["path"] = {a, b, c};
        if (!pipe(st).submitEdit(st, json::array({op}), "Run added.")) simClickFail(pipe(st).lastError());
        return true;
    });
    step("piping_solve_form", [=](AppState& st) {
        if (!pipeIdle(st)) return false;
        if (pipe(st).network().value("runs", json::array()).size() != 1) {
            simClickFail(pipe(st).network().dump()); return false;
        }
        st.simManager->handleCommand(st, "sim_piping_solve");
        return true;
    });
    press("pressure_tool", "Pressure");
    step("pressure_tool_on", [=](AppState& st) {
        return simClickCheck(pipe(st).endTool() == Piping::EndTool::Condition, {});
    });
    shoot("pressure_tool_shot", "01_piping_pressure_tool.png");
    world("pressure_on_start", a);
    step("pressure_stored", [=](AppState& st) {
        return simClickCheck(condition(st, 0).contains("pressure") &&
                             pipe(st).endTool() == Piping::EndTool::Condition,
                             pipe(st).setupDefinition(Piping::Form::Solve));
    });
    world("pressure_on_end", c);
    press("demand_tool", "Demand");
    press("demand_from_list", "Run 1 \xc2\xb7 Run end");
    step("demand_replaces_pressure", [=](AppState& st) {
        const auto end = condition(st, 1);
        return simClickCheck(!end.is_null() && !end.contains("pressure") && condition(st, 0).contains("pressure"),
                             pipe(st).setupDefinition(Piping::Form::Solve));
    });
    shoot("conditions_shot", "02_piping_conditions.png");
    step("piping_escape", [](AppState&) { return g_simClick.input.key(ImGuiKey_Escape); });
    step("piping_tool_ended", [=](AppState& st) {
        return simClickCheck(pipe(st).endTool() == Piping::EndTool::None, {});
    });
    world("select_end_first", c);
    press("then_tool", "Head");
    step("tool_applies_to_selected", [=](AppState& st) {
        return simClickCheck(condition(st, 1).contains("head"), pipe(st).setupDefinition(Piping::Form::Solve));
    });
    press("demand_again", "Demand");
    world("demand_on_end", c);
    step("piping_escape_again", [](AppState&) { return g_simClick.input.key(ImGuiKey_Escape); });
    const auto firstEnd = [pipe](AppState& st) {
        return pipe(st).setupDefinition(Piping::Form::Solve)["boundary"][0].value("end", std::string());
    };
    step("drag_end_to_pressure", [](AppState&) { return simClickDrag("Run 1 \xc2\xb7 Run end", "Pick run end"); });
    step("dragged_end_stored", [=](AppState& st) { return simClickCheck(firstEnd(st) == "end", firstEnd(st)); });
    step("drag_start_to_pressure", [](AppState&) { return simClickDrag("Run 1 \xc2\xb7 Run start", "Pick run end"); });
    step("dragged_start_stored", [=](AppState& st) { return simClickCheck(firstEnd(st) == "start", firstEnd(st)); });
    step("piping_solve", [](AppState&) {
        ImVec2 p;
        if (g_simClick.input.phase == 0 && !siFooterAction("Solve network", p)) return false;
        return g_simClick.input.click(g_simClick.input.phase == 0 ? p : g_simClick.input.point);
    });
    step("piping_solved", [=](AppState& st) {
        if (!pipeIdle(st)) return false;
        return simClickCheck(pipe(st).solveResult().value("ok", false), pipe(st).solveResult());
    });
    shoot("solved_shot", "03_piping_solved.png");

    // ---- internal CFD ports on the same run ----
    step("cfd_form", [](AppState& st) { st.simManager->handleCommand(st, "sim_piping_flow"); return true; });
    // A drawn run brings its own ports, so pick them for a modelled solid, starting from swapped ones.
    step("cfd_solid", [=](AppState& st) {
        auto setup = pipe(st).setupDefinition(Piping::Form::Flow);
        setup.erase("fluid_source");
        setup["inlet"]["point"] = {c[0], c[1], c[2]};
        setup["outlet"]["point"] = {a[0], a[1], a[2]};
        std::string err;
        if (!pipe(st).configureSetup(st, Piping::Form::Flow, setup, err)) { simClickFail(err); return false; }
        return true;
    });
    press("inlet_tool", "Pick Inlet");
    world("inlet_on_start", a);
    press("outlet_tool", "Pick Outlet");
    shoot("outlet_tool_shot", "04_cfd_outlet_tool.png");
    world("outlet_on_end", c);
    step("cfd_ports_stored", [=](AppState& st) {
        const auto setup = pipe(st).setupDefinition(Piping::Form::Flow);
        const auto near = [&](const char* key, const std::array<float, 3>& at) {
            const auto p = setup.value(key, json::object()).value("point", json::array());
            if (p.size() != 3) return false;
            for (int k = 0; k < 3; ++k)
                if (!p[k].is_number() || std::fabs(p[k].get<double>() - at[k]) > 0.5) return false;
            return true;
        };
        return simClickCheck(near("inlet", a) && near("outlet", c), setup);
    });
    shoot("cfd_shot", "05_cfd_ports.png");

    // ---- duct order by click then click ----
    step("duct_form", [=](AppState& st) {
        if (!pipeIdle(st)) return false;
        st.simManager->handleCommand(st, "sim_piping_duct");
        if (!pipe(st).applySetupPreset(st, Piping::Form::Duct, 0)) simClickFail("duct preset refused");
        return true;
    });
    const auto segment = [pipe](AppState& st, int index) {
        const auto rows = pipe(st).setupDefinition(Piping::Form::Duct).value("segments", json::array());
        return index < (int)rows.size() ? rows[index].value("id", json()).dump() : std::string();
    };
    const auto pressPrefix = [](const char* prefix, bool last) {
        auto& in = g_simClick.input;
        if (in.phase > 0) return in.click(in.point);
        const json* hit = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("enabled", true) && !item.value("text_only", false) &&
                item.value("label", std::string()).rfind(prefix, 0) == 0 && (last || !hit))
                hit = &item;
        if (!hit) { shotScrollTo(prefix); return false; }
        if (!hit->value("visible", false)) { shotScrollTo(hit->value("label", std::string()).c_str()); return false; }
        return in.click(shotPoint(*hit));
    };
    step("duct_move_last", [=](AppState& st) {
        g_simClick.ids = {segment(st, 0), segment(st, 1)};
        return pressPrefix("Move ", false);
    });
    shoot("duct_moving_shot", "06_duct_moving.png");
    press("duct_place_last", "Place last");
    step("duct_reordered", [=](AppState& st) {
        return simClickCheck(!g_simClick.ids[1].empty() && segment(st, 0) == g_simClick.ids[1],
                             pipe(st).setupDefinition(Piping::Form::Duct));
    });

    // ---- hydraulics: place, step, size by clicking the schematic ----
    const auto hyd = [](AppState& st) -> ui::HydraulicPanel& { return st.simManager->hydraulic(); };
    const auto hydIdle = [hyd](AppState& st) { return !hyd(st).busy(); };
    step("hydraulic_new", [=](AppState& st) {
        if (!pipeIdle(st) || !hydIdle(st)) return false;
        st.simManager->handleCommand(st, "sim_hyd_new");
        return true;
    });
    step("hydraulic_template", [=](AppState& st) {
        if (!hydIdle(st)) return false;
        if (!hyd(st).applyTemplate(st, "cylinder_circuit")) simClickFail(hyd(st).lastError());
        return true;
    });
    const auto component = [hyd](AppState& st, const char* type) {
        for (const auto& row : hyd(st).circuit().value("components", json::array()))
            if (row.value("type", std::string()) == type) return row;
        return json();
    };
    const auto clickComponent = [=](AppState& st, const char* type) {
        if (g_simClick.input.phase > 0) return g_simClick.input.click(g_simClick.input.point);
        const auto row = component(st, type);
        if (row.is_null()) { simClickFail(std::string("no ") + type); return false; }
        const auto p = hyd(st).schematicScreenPosition(row["position"][0].get<double>(), row["position"][1].get<double>());
        return g_simClick.input.click(ImVec2(p.first, p.second));
    };
    step("hydraulic_simulate_form", [=](AppState& st) {
        if (!hydIdle(st)) return false;
        hyd(st).openSimulationSetup();
        hyd(st).clearSchedule();
        return true;
    });
    press("step_tool", "Click valves");
    step("step_on_valve", [=](AppState& st) { return clickComponent(st, "valve_directional"); });
    step("step_on_valve_again", [=](AppState& st) { return clickComponent(st, "valve_directional"); });
    step("steps_stored", [=](AppState& st) {
        const auto rows = hyd(st).simulationDefinition().value("valve_schedule", json::array());
        return simClickCheck(rows.size() == 2, rows);
    });
    shoot("steps_shot", "07_hydraulic_steps.png");
    press("step_tool_off", "Clicking valves\xe2\x80\xa6");
    step("cylinder_shows_load", [=](AppState& st) { return clickComponent(st, "cylinder_linear"); });
    shoot("load_shot", "08_hydraulic_load.png");
    step("hydraulic_size_form", [](AppState& st) { st.simManager->handleCommand(st, "sim_hyd_size_pump"); return true; });
    step("pump_picked", [=](AppState& st) { return clickComponent(st, "pump"); });
    shoot("size_shot", "09_hydraulic_size_pump.png");
    step("hydraulic_circuit_form", [=](AppState& st) {
        st.simManager->handleCommand(st, "sim_hyd_add");
        g_simClick.ids[0] = std::to_string(hyd(st).circuit().value("components", json::array()).size());
        return true;
    });
    press("palette_tool", "Filter");
    const auto place = [=](AppState& st, double dx) {
        if (g_simClick.input.phase > 0) return g_simClick.input.click(g_simClick.input.point);
        if (!hydIdle(st)) return false;
        const auto row = component(st, "cylinder_linear");
        const auto p = hyd(st).schematicScreenPosition(row["position"][0].get<double>() + dx, row["position"][1].get<double>());
        return g_simClick.input.click(ImVec2(p.first, p.second));
    };
    step("place_first", [=](AppState& st) { return place(st, -110.0); });
    step("place_second", [=](AppState& st) { return place(st, 110.0); });
    step("two_placed", [=](AppState& st) {
        if (!hydIdle(st)) return false;
        const auto rows = hyd(st).circuit().value("components", json::array());
        return simClickCheck(std::to_string(rows.size() - 2) == g_simClick.ids[0], rows);
    });
    shoot("placed_shot", "10_hydraulic_placed.png");

    step("palette_escape", [](AppState&) { return g_simClick.input.key(ImGuiKey_Escape); });
    press("palette_tool_again", "Filter");
    step("palette_escape_over_form", [](AppState&) { return g_simClick.input.key(ImGuiKey_Escape); });
    step("place_nothing", [=](AppState& st) { return place(st, 220.0); });
    step("escape_ended_tool", [=](AppState& st) {
        if (!hydIdle(st)) return false;
        const auto rows = hyd(st).circuit().value("components", json::array());
        return simClickCheck(std::to_string(rows.size() - 2) == g_simClick.ids[0], rows.size());
    });

    // ---- EM ----
    step("em_open", [=](AppState& st) {
        if (!hydIdle(st)) return false;
        st.simManager->handleCommand(st, "sim_em_sweep");
        return true;
    });
    press("em_palette", "Apply waveguide preset");
    press("em_standard", "WR-75");
    step("em_standard_stored", [](AppState& st) {
        const auto p = st.simManager->activeEmParameters();
        return simClickCheck(p.value("standard", std::string()) == "WR-75", p);
    });
    shoot("em_shot", "11_em_standard.png");

    // ---- circuit: probes and source from the palette and from the schematic selection ----
    step("circuit_open", [](AppState& st) {
        json made;
        std::string err;
        if (!st.worker.call("ecad_design", {{"request", "RC low-pass filter with 1000 Hz cutoff"}, {"name", "Click RC"}},
                            made, err) || !made.value("ok", false)) {
            simClickFail(err.empty() ? made.dump() : err); return false;
        }
        const int part = st.activeTab;
        json schematic;
        if (!st.worker.call("ecad_tree", {{"doc_id", made.value("doc_id", std::string())}}, schematic, err)) {
            simClickFail(err); return false;
        }
        st.addEcadTab("sch", made.value("doc_id", std::string()), made.value("revision", 0), "Click RC");
        ui::ecadPrimeActiveApp(st);
        ui::ecadEditorMirror().setDocId(st.ecadDocId);
        ui::ecadEditorLoadResponse(schematic);
        g_simClick.ids[0] = std::to_string(part);
        return true;
    });
    step("schematic_selected", [](AppState& st) {
        if (st.activeTab < 0) return false;
        // The wire a person would have clicked: the first one on a named net.
        std::string net;
        for (const auto& wire : ui::ecadEditorMirror().wires())
            if (net.empty() && !wire.net.empty() && wire.net != "GND" && wire.net != "0" && wire.net != "OUT") {
                ui::ecadEditorSelect("wire:" + wire.id);
                net = wire.net;
            }
        if (net.empty()) return false;
        g_simClick.ids[1] = net;
        st.switchToTab(std::stoi(g_simClick.ids[0]));
        st.simManager->handleCommand(st, "sim_circuit_dc");
        return true;
    });
    const auto probes = [](AppState& st) {
        return st.simManager->electronicsSetup()["study"].value("probes", json::array());
    };
    press("probe_selection", "Probe schematic selection");
    step("selection_probed", [=](AppState& st) {
        return simClickCheck(probes(st) == json::array({"V(" + g_simClick.ids[1] + ")"}),
                             {{"net", g_simClick.ids[1]}, {"probes", probes(st)}});
    });
    press("palette_probe", "V(OUT)");
    step("palette_probe_toggled", [=](AppState& st) {
        const auto now = probes(st);
        return simClickCheck(g_simClick.ids[1] != "OUT" &&
                             std::find(now.begin(), now.end(), json("V(OUT)")) != now.end(), now);
    });
    press("palette_probe_again", "V(OUT)");
    step("drag_probe", [=](AppState& st) {
        const auto now = probes(st);
        if (g_simClick.input.phase == 0 && std::find(now.begin(), now.end(), json("V(OUT)")) != now.end()) {
            simClickFail("the second click kept the probe"); return false;
        }
        return simClickDrag("V(OUT)", "Probe schematic selection");
    });
    step("dragged_probe_stored", [=](AppState& st) {
        const auto now = probes(st);
        return simClickCheck(std::count(now.begin(), now.end(), json("V(OUT)")) == 1, now);
    });
    shoot("circuit_shot", "12_circuit_dc.png");

    // ---- firmware checks ----
    step("firmware_open", [](AppState& st) { st.simManager->handleCommand(st, "sim_firmware_setup"); return true; });
    press("firmware_check", "+ Pin level");
    shoot("firmware_shot", "13_firmware_checks.png");

    // ---- motion: joints, masses and loads by clicking components ----
    step("motion_assembly", [](AppState& st) {
        const auto why = simClickMotionAssembly(st, g_simClick.dir);
        if (!why.empty()) simClickFail(why);
        st.yaw = 35; st.pitch = 25;
        return true;
    });
    step("motion_study", [](AppState& st) {
        // Studies are refused until the new assembly's own list is read.
        const auto context = ui::commandContext(st);
        if (!st.simManager || !st.hasDocMesh || context.studyListPending || !context.studyFactsCurrent) return false;
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation;
        st.simManager->handleCommand(st, "sim_new_motion");
        return true;
    });
    const auto motion = [](AppState& st) { return st.simManager->activeStudyDefinition().value("motion", json::object()); };
    step("motion_setup", [](AppState& st) {
        if (ui::commandContext(st).simCreationPending || st.simManager->activeStudyDefinition().empty()) return false;
        st.simManager->handleCommand(st, "sim_motion_setup");
        return true;
    });
    press("joint_tool", "Pick in 3D view");
    world("joint_on_arm", {0, 0, 60});
    step("joint_driven", [=](AppState& st) {
        return simClickCheck(motion(st).value("drivers", json::array()).size() == 1, motion(st));
    });
    press("joint_tool_off", "Picking\xe2\x80\xa6");
    step("forces_on", [](AppState&) {   // the setup's second checkbox; its label is drawn, not an id
        auto& in = g_simClick.input;
        if (in.phase > 0) return in.click(in.point);
        const json* hit = nullptr;
        int boxes = 0;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", std::string()) == "##kit_check") { hit = &item; ++boxes; }
        if (boxes < 2) { shotScrollTo("Calculate joint forces"); return false; }
        if (!hit->value("visible", false)) { shotScrollTo("##kit_check", nullptr, false, hit); return false; }
        return in.click(shotPoint(*hit));
    });
    step("forces_stored_on", [=](AppState& st) {
        return simClickCheck(motion(st).contains("dynamics"), motion(st));
    });
    press("density_tool", "Density");
    step("density_on_ground", [](AppState&) { return simClickRow(0); });
    press("mass_tool", "Mass");
    world("mass_on_arm", {0, 0, 60});
    press("load_tool", "Load");
    world("load_on_arm", {0, 0, 60});
    step("forces_stored", [=](AppState& st) {
        const auto dyn = motion(st).value("dynamics", json::object());
        const auto loads = dyn.value("loads", json::array());
        return simClickCheck(dyn.value("densities", json::object()).contains(g_simClick.ids[0]) &&
                             dyn.value("masses", json::object()).contains(g_simClick.ids[1]) &&
                             loads.size() == 1 && loads[0].value("component", std::string()) == g_simClick.ids[1], dyn);
    });
    shoot("forces_shot", "14_motion_forces.png");
    step("motion_run", [](AppState&) {
        ImVec2 p;
        if (g_simClick.input.phase == 0 && !siFooterAction("Run Motion", p)) return false;
        return g_simClick.input.click(g_simClick.input.phase == 0 ? p : g_simClick.input.point);
    });
    step("motion_ran", [](AppState& st) {
        if (st.simManager->runUi().running) return false;
        const auto result = st.simManager->activeStudyResult();
        if (!result.is_object() || result.empty()) return false;
        // 1 kg and 100 N on the arm: at rest the joint carries 9.81 N + 100 N.
        const double force = result.value(json::json_pointer("/frames/0/reactions/0/force_mag_n"), 0.0);
        return simClickCheck(std::fabs(force - 109.81) < 0.01, {{"joint_force_n", force}});
    });
    step("motion_results", [](AppState& st) { st.simManager->handleCommand(st, "sim_results"); return true; });
    shoot("motion_shot", "15_motion_result.png");
}

void simClickTick(AppState& st) {
    auto& C = g_simClick;
    if (!C.init) {
        C.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        C.want = st.shot && mode && std::strcmp(mode, "simclick") == 0;
        if (C.want) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            C.dir = std::string(repo ? repo : ".") + "/scratch/simclick_shots";
            std::error_code ec;
            std::filesystem::create_directories(C.dir, ec);
            C.report = {{"scenario", "simclick"}, {"ok", false}, {"checks", nlohmann::json::array()},
                        {"captures", nlohmann::json::array()}};
            C.stepStart = pipingNow();
            simClickBuild(C);
        }
    }
    if (!C.want || C.done) return;
    ui::audit::observedItems();
    if (!st.workerStarted || st.frame < 5 || !C.capture.empty()) return;
    if (C.settle > 0) { --C.settle; return; }
    if (!C.queued.empty()) { C.capture = C.queued; C.queued.clear(); return; }
    // The first request also starts the Python services, which is slow on a busy PC.
    if (pipingNow() - C.stepStart > 180.0) { simClickFail("the step did not finish in 180 s"); return; }
    if (!C.steps[C.step].second(st) || C.done) return;
    std::printf("simclick: %s\n", C.steps[C.step].first);
    std::fflush(stdout);
    C.stepStart = pipingNow();
    if (C.queued.empty()) C.settle = 4;
    if (++C.step < C.steps.size()) return;
    C.report["ok"] = C.done = true;
}

bool simClickEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& C = g_simClick;
    if (!C.want) return false;
    ++st.frame;
    if (C.done && !C.queued.empty()) { C.capture = C.queued; C.queued.clear(); }
    if (!C.capture.empty()) {
        writeBackbufferPng(C.capture.c_str(), dw, dh, C.done ? screenshotPath : nullptr);
        C.report["captures"].push_back(C.capture);
        C.capture.clear();
    }
    std::ofstream out(C.dir + "/simclick_report.json", std::ios::trunc);
    out << C.report.dump(2) << '\n';
    out.close();
    swapScenarioFrame(st.win);
    done = C.done;
    if (done && C.failed) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}

}  // namespace scenario_detail
