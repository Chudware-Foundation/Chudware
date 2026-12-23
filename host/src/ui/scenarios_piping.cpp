#include "scenarios_internal.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../renderer.h"
#include "camera_anim.h"
#include "evaluate_dialogs.h"
#include "sim_manager.h"
#include "ui_audit.h"
#include "viewport_panel.h"
#include "layout.h"
#include "sim/sim_scene.h"
#include "firmware/fw_workspace.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace scenario_detail {

// ---------- piping scenario (CHUDWARE_SHOT=piping) ----------
// A fresh part with a 200 mm box in the way opens Simulate > Piping; a 2" sch 40 pipe is routed
// from -X to +X (the engine injects the box as an obstacle through doc_id, so the route has to
// bend around it), then Solve, ASME B31.3 Spec Check and BOM run through the panel's own button
// entry points. The network must come back from sim_study_list as a piping_network study holding
// all three results (so it saves with the .step+), then Internal CFD solves inside the pipe. Each
// panel state is captured to scratch/piping_shots with a JSON report; a failure exits non-zero.
// CHUDWARE_SHOT=pipingforms leaves out the CFD solve, the slow part.
// State is file-local because the scenario drives only public SimManager / PipingPanel entry points.
struct PipingShot {
    bool init = false, want = false, done = false, failed = false, specSetupShot = false, formsOnly = false;
    int step = 0, settle = 0, captureWait = 0, idleFrames = 0;
    std::string dir, capture, queued;
    nlohmann::json report;
    double waitStart = 0.0;
};
static PipingShot g_piping;

static void pipingFail(const std::string& code, const std::string& detail) {
    std::printf("piping: FAILED [%s] %s\n", code.c_str(), detail.c_str());
    std::fflush(stdout);
    g_piping.report["ok"] = false;
    g_piping.report["failure"] = {{"code", code}, {"detail", detail}, {"step", g_piping.step}};
    g_piping.failed = true;
    g_piping.done = true;
    g_piping.queued.clear();
    g_piping.capture = g_piping.dir + "/piping_FAILED.png";
}

void pipingShotTick(AppState& st) {
    PipingShot& P = g_piping;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.formsOnly = mode && std::strcmp(mode, "pipingforms") == 0;
        P.want = st.shot && mode && (P.formsOnly || std::strcmp(mode, "piping") == 0);
        if (P.want) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            P.dir = std::string(repo ? repo : ".") + "/scratch/piping_shots";
            std::error_code ec;
            std::filesystem::create_directories(P.dir, ec);
            P.report = {{"scenario", "piping"}, {"ok", false},
                        {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
        }
    }
    if (!P.want || P.done) return;
    if (!st.workerStarted || st.frame < 5) return;
    if (!P.capture.empty()) return;  // endFrame consumes it
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) {
        P.capture = P.queued;
        P.queued.clear();
        return;
    }

    const int kSettle = 8;
    const double kTimeoutS = 180.0;
    auto shoot = [&](const char* name) {
        P.queued = P.dir + "/" + name;
        P.settle = kSettle * 2;
    };
    ui::SimManager* sm = st.simManager;
    if (P.step > 1 && !sm) {
        pipingFail("no_sim_manager", "the part lost its Simulation manager");
        return;
    }
    // True while the panel's request (or its study save) is still in flight.
    auto waiting = [&](const char* what) -> bool {
        if (!sm->piping().busy() && !st.rpc.busy()) return false;
        if (pipingNow() - P.waitStart > kTimeoutS)
            pipingFail(std::string(what) + "_timeout",
                       "no answer after " + std::to_string((int)kTimeoutS) + " s");
        return true;
    };
    auto launch = [&](const char* cmd, bool (ui::PipingPanel::*run)(AppState&), const char* what) {
        sm->handleCommand(st, cmd);
        if (!(sm->piping().*run)(st)) {
            pipingFail(std::string(what) + "_not_started", sm->piping().lastError());
            return;
        }
        P.waitStart = pipingNow();
        ++P.step;
    };
    auto flowRunning = [&]() -> bool {
        if (!sm->piping().busy() && !st.rpc.busy()) return false;
        if (pipingNow() - P.waitStart > 420.0) pipingFail("flow_timeout", "no answer after 420 s");
        return true;
    };
    auto refused = [&](const char* what) -> bool {
        if (sm->piping().lastError().empty()) return false;
        pipingFail(std::string(what) + "_refused", sm->piping().lastError());
        return true;
    };

    switch (P.step) {
        case 0: {  // part with a 200 mm cube centred on the origin: the obstacle
            std::string err;
            if (!st.docMirror.newPart(st.worker, err)) { pipingFail("new_part", err); return; }
            st.clearViewportForNewDoc();
            st.addDocTab(false);
            auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
            nlohmann::json ops = nlohmann::json::array();
            ops.push_back({{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Obstacle"},
                {"params", {{"length", dim(200.0)}, {"width", dim(200.0)}, {"height", dim(200.0)}}},
                {"centered", true}}}});
            auto r = st.docMirror.applyOps(st.worker, ops);
            if (!r.ok) { pipingFail("obstacle", r.error_message); return; }
            if (r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)) {
                pipingFail("obstacle_mesh", err.empty() ? "obstacle returned no mesh" : err); return;
            }
            std::printf("piping: obstacle box 200 mm at the origin (rev %d)\n", r.revision);
            std::fflush(stdout);
            st.yaw = 35; st.pitch = 30; st.zoom = 0.6f;
            P.settle = 3;
            P.idleFrames = 0;
            ++P.step;
            return;
        }
        case 1: {  // Simulate workspace, Piping tab, new network
            if (!sm) {
                if (++P.idleFrames > 120) pipingFail("no_sim_manager", "the part has no Simulation manager");
                return;
            }
            if (st.rpc.busy()) return;
            st.activeWorkspace = AppState::Workspace::Simulate;
            st.leftPaneTab = AppState::LP_Simulation;
            st.showRibbon = true;
            st.showSimulationTools = true;
            sm->handleCommand(st, "sim_piping_new");
            if (!sm->piping().isOpen()) { pipingFail("panel", "sim_piping_new did not open the panel"); return; }
            P.waitStart = pipingNow();
            ++P.step;
            return;
        }
        case 2: {  // route a 2" line straight through where the box is
            if (waiting("new_network")) return;
            const double start[3] = {-400.0, 0.0, 0.0}, end[3] = {400.0, 0.0, 0.0};
            const double dir[3] = {1.0, 0.0, 0.0};
            sm->piping().setRouteEndpoints(start, dir, end, dir);
            sm->piping().setRouteSpec(2.0, "40", "A106-B", 50.0);
            launch("sim_piping_route", &ui::PipingPanel::runRoute, "route");
            return;
        }
        case 3: {
            if (waiting("route")) return;
            if (refused("route")) return;
            const nlohmann::json& rt = sm->piping().lastRoute();
            const int bends = rt.value("bends", 0);
            const double clearance = rt.value("min_clearance_mm", -1.0);
            const nlohmann::json& net = sm->piping().network();
            const auto runs = net.is_object() ? net.value("runs", nlohmann::json::array())
                                              : nlohmann::json::array();
            std::printf("piping: routed %s length %.1f mm, %d bends, min clearance %.1f mm, %zu run(s)\n",
                        rt.value("run_id", std::string("?")).c_str(), rt.value("length_mm", 0.0), bends,
                        clearance, runs.size());
            std::fflush(stdout);
            P.report["route"] = rt;
            if (runs.size() != 1) { pipingFail("route_runs", "expected 1 run, got " + std::to_string(runs.size())); return; }
            if (bends < 2) { pipingFail("route_straight", "the route did not bend around the box"); return; }
            if (clearance < 49.9) { pipingFail("route_clearance", "min clearance " + std::to_string(clearance) + " mm < 50 mm"); return; }
            shoot("piping_01_route.png");
            ++P.step;
            return;
        }
        case 4:
            launch("sim_piping_solve", &ui::PipingPanel::runSolve, "solve");
            return;
        case 5: {
            if (waiting("solve")) return;
            if (refused("solve")) return;
            const nlohmann::json& s = sm->piping().solveResult();
            const auto links = s.value("links", nlohmann::json::array());
            std::printf("piping: solve converged=%d links=%zu\n", (int)s.value("converged", false), links.size());
            std::fflush(stdout);
            P.report["solve"] = s;
            if (!s.value("converged", false) || links.empty()) { pipingFail("solve_result", s.dump()); return; }
            shoot("piping_02_solve.png");
            ++P.step;
            return;
        }
        case 6:
            if (!P.specSetupShot) {
                P.specSetupShot = true;
                sm->handleCommand(st, "sim_piping_spec");
                shoot("piping_03_spec_setup.png");
                return;
            }
            launch("sim_piping_spec", &ui::PipingPanel::runSpecCheck, "spec");
            return;
        case 7: {
            if (waiting("spec")) return;
            if (refused("spec")) return;
            const nlohmann::json& s = sm->piping().specResult();
            const auto runs = s.value("runs", nlohmann::json::array());
            std::printf("piping: B31.3 all_pass=%d runs=%zu\n", (int)s.value("all_pass", false), runs.size());
            std::fflush(stdout);
            P.report["spec_check"] = s;
            if (runs.empty()) { pipingFail("spec_result", s.dump()); return; }
            shoot("piping_03_spec.png");
            ++P.step;
            return;
        }
        case 8:
            launch("sim_piping_bom", &ui::PipingPanel::runBom, "bom");
            return;
        case 9: {
            if (waiting("bom")) return;
            if (refused("bom")) return;
            const nlohmann::json& b = sm->piping().bomResult();
            const auto items = b.value("items", nlohmann::json::array());
            std::printf("piping: BOM items=%zu totals=%s\n", items.size(),
                        b.value("totals", nlohmann::json::object()).dump().c_str());
            std::fflush(stdout);
            P.report["bom"] = b;
            if (items.empty()) { pipingFail("bom_result", b.dump()); return; }
            shoot("piping_04_bom.png");
            ++P.step;
            return;
        }
        case 10: {  // the network and all three results are a study of the document
            if (st.rpc.busy()) return;
            const std::string id = sm->piping().networkStudyId();
            nlohmann::json res;
            std::string err;
            if (!st.worker.call("sim_study_list", {{"doc_id", st.docMirror.docId()}}, res, err, 15000) ||
                !res.is_object()) {
                pipingFail("study_list", err);
                return;
            }
            nlohmann::json found;
            for (const auto& s : res.value("studies", nlohmann::json::array()))
                if (s.is_object() && s.value("id", std::string()) == id) found = s;
            if (id.empty() || !found.is_object() || found.value("type", std::string()) != "piping_network") {
                pipingFail("study_missing", "no piping_network study '" + id + "' in sim_study_list");
                return;
            }
            const auto results = found.value("results", nlohmann::json::object());
            for (const char* k : {"solve", "spec_check", "bom"})
                if (!results.contains(k)) {
                    pipingFail("study_incomplete", std::string("persisted network lacks results.") + k);
                    return;
                }
            P.report["study_id"] = id;
            std::printf("piping: study %s persisted with solve + spec_check + bom\n", id.c_str());
            std::fflush(stdout);
            P.step = P.formsOnly ? 13 : 11;
            return;
        }
        case 11: {  // Turbulent water through the bends: refused, the solver would read it low
            launch("sim_piping_flow", &ui::PipingPanel::runFlow, "flow");
            return;
        }
        case 12: {
            if (flowRunning()) return;
            const std::string why = sm->piping().lastError();
            if (why.find("OpenFOAM") == std::string::npos) { pipingFail("flow_not_refused", why); return; }
            P.report["flow_refusal"] = why;
            shoot("piping_05_refused.png");
            P.step = 19;
            return;
        }
        case 19: {  // Heavy oil is laminar; coarse so the check stays short
            sm->handleCommand(st, "sim_piping_flow");
            auto setup = sm->piping().setupDefinition(ui::PipingPanel::Form::Flow);
            for (const char* k : {"fluid", "flow_m3s"}) setup.erase(k);
            setup.update({{"voxel_mm", 4.4}, {"density_kgm3", 900.0}, {"viscosity_pas", 0.1},
                          {"mean_velocity_ms", 1.0}});
            std::string err;
            if (!sm->piping().configureSetup(st, ui::PipingPanel::Form::Flow, setup, err)) {
                pipingFail("flow_setup", err);
                return;
            }
            launch("sim_piping_flow", &ui::PipingPanel::runFlow, "flow");
            return;
        }
        case 20: {
            if (flowRunning()) return;
            const nlohmann::json& f = sm->piping().flowResult();   // reset when this run started
            if (!f.is_object()) { pipingFail("flow_refused", sm->piping().lastError()); return; }
            const double dp = f.value("dp_pa", 0.0), ratio = f.value("cfd_over_one_d", 0.0);
            std::printf("piping: internal CFD drop %.1f Pa, %.2f x the 1-D estimate\n", dp, ratio);
            std::fflush(stdout);
            P.report["flow"] = f;
            // Only a wrong bore or port is this far out.
            if (!(dp > 0) || !(ratio > 0.5 && ratio < 4)) { pipingFail("flow_result", f.dump()); return; }
            shoot("piping_06_flow.png");
            P.step = 13;
            return;
        }
        case 13:    // a check valve in the line, selected, then the network's runs
            sm->handleCommand(st, "sim_piping_fitting");
            sm->piping().setTool(st, ui::PipingPanel::Tool::None);
            if (!sm->piping().submitEdit(st, nlohmann::json::array({{{"op", "add_fitting"}, {"type", "valve"},
                    {"at", {-350, 0, 0}}, {"params", {{"valve_type", "check_swing"}}}}}), "Check valve added")) {
                pipingFail("check_valve", sm->piping().lastError());
                return;
            }
            P.waitStart = pipingNow();
            ++P.step;
            return;
        case 14: {
            if (sm->piping().editPending() || waiting("check_valve")) return;
            if (refused("check_valve")) return;
            for (const auto& f : sm->piping().network().value("fittings", nlohmann::json::array()))
                if (f.value("type", std::string()) == "valve")
                    sm->piping().selectFitting(st, f.value("id", std::string()));
            shoot("piping_06_check_valve.png");
            ++P.step;
            return;
        }
        case 15:
            if (!sm->piping().openStudyNamed(st, sm->piping().network().value("name", std::string()))) {
                pipingFail("reopen", "the saved network is not in the study list");
                return;
            }
            sm->piping().selectRun(st, "r1");
            shoot("piping_07_network.png");
            ++P.step;
            return;
        case 16: {  // the same network as saved when the joint factor defaulted to 1.0, with its old pass
            auto params = sm->piping().setupDefinition(ui::PipingPanel::Form::Network);
            params["spec_inputs"].erase("joint_factor_set");
            params["spec_inputs"]["joint_factor"] = 1.0;
            for (auto& run : params["piping"]["runs"]) run["material"] = "A53-B";
            st.rpc.call("sim_study_add",
                        {{"doc_id", st.docMirror.docId()},
                         {"study", {{"type", "piping_network"}, {"name", "Old network"}, {"params", params},
                                    {"results", {{"spec_check", {{"ok", true}, {"all_pass", true}}}}}}}},
                        [sm, &st](const core::RpcResult&) { sm->refresh(st); }, 15000);
            P.waitStart = pipingNow();
            ++P.step;
            return;
        }
        case 17: {
            if (!sm->piping().openStudyNamed(st, "Old network")) {
                if (pipingNow() - P.waitStart > kTimeoutS)
                    pipingFail("old_document_timeout", "the saved study never reached the study list");
                return;
            }
            const auto opened = sm->piping().setupDefinition(ui::PipingPanel::Form::Network);
            if (!opened["spec_inputs"]["joint_factor"].is_null() || !sm->piping().specResult().is_null()) {
                pipingFail("old_joint_factor", opened["spec_inputs"].dump());
                return;
            }
            shoot("piping_08_old_document.png");
            ++P.step;
            return;
        }
        case 18:
            P.report["ok"] = true;
            P.done = true;
            return;
        default:
            return;
    }
}

// Per-step capture + frame-loop control for the piping scenario. Returns false when the scenario
// is not active; otherwise `breakLoop` says whether the run is over.
bool pipingShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    PipingShot& P = g_piping;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty() && (!st.rpc.busy() || ++P.captureWait > 600)) {
        std::error_code ec;
        std::filesystem::create_directories(P.dir, ec);
        if (!P.failed && P.capture.find("01_route") != std::string::npos) {
            std::vector<std::array<float, 3>> points;
            for (const auto& run : st.simManager->piping().network().value("runs", nlohmann::json::array())) {
                const auto path = run.value("path", nlohmann::json::array());
                for (size_t i = 1; i < path.size(); ++i) for (float t : {0.25f, 0.5f, 0.75f}) {
                    std::array<float, 3> p;
                    for (int k = 0; k < 3; ++k)
                        p[k] = path[i-1][k].get<float>() * (1-t) + path[i][k].get<float>() * t;
                    if (std::fabs(p[0]) > 220) points.push_back(p);
                }
            }
            auto check = sceneShotPixels(st, points);
            check["name"] = "routed_pipe_visible";
            P.report["checks"].push_back(check);
            if (!check.value("ok", false)) pipingFail("routed_pipe_invisible", check.dump());
        }
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        std::printf("piping: screenshot -> %s (%dx%d)\n", P.capture.c_str(), dw, dh);
        std::fflush(stdout);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
        P.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (P.done && P.capture.empty()) {
        const std::string path = P.dir + "/piping_report.json";
        std::ofstream out(path, std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        std::printf("piping: report -> %s ok=%d\n", path.c_str(), (int)P.report.value("ok", false));
        std::fflush(stdout);
        if (P.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// ---------- wall-thickness study (CHUDWARE_SHOT=thickness) ----------
struct ThicknessShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0.0;
    std::string dir;
    nlohmann::json report;
};
static ThicknessShot g_thickness;

static void thicknessFail(const std::string& detail) {
    auto& shot = g_thickness;
    shot.failed = shot.done = true;
    shot.report["ok"] = false;
    shot.report["error"] = detail;
    std::fprintf(stderr, "thickness: FAILED: %s\n", detail.c_str());
    std::fflush(stderr);
}

void thicknessShotTick(AppState& st) {
    auto& shot = g_thickness;
    if (!shot.init) {
        shot.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        shot.want = st.shot && mode && std::strcmp(mode, "thickness") == 0;
        if (!shot.want) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        shot.dir = std::string(repo ? repo : ".") + "/scratch/thickness_shots";
        std::error_code ec;
        std::filesystem::create_directories(shot.dir, ec);
        shot.report = {{"scenario", "thickness"}, {"ok", false}};
        shot.started = pipingNow();
        if (ec) thicknessFail("Could not create capture directory: " + ec.message());
    }
    if (!shot.want || shot.done) return;
    if (pipingNow() - shot.started > 180.0) {
        thicknessFail("Timed out waiting for the wall-thickness study.");
        return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    if (shot.settle > 0) { --shot.settle; return; }
    if (st.rpc.busy()) return;
    if (shot.step == 0) {
        std::string error;
        if (!st.docMirror.newPart(st.worker, error)) { thicknessFail(error); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
        auto box = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Thickness study blank"},
                {"params", {{"length", dim(40)}, {"width", dim(30)}, {"height", dim(20)}}},
                {"centered", true}}}}}));
        if (!box.ok) { thicknessFail("Box: " + box.error_message); return; }
        nlohmann::json top;
        double topZ = -std::numeric_limits<double>::infinity();
        for (int face = 1; face <= 6; ++face) {
            const std::string selector = st.docMirror.resolvePick(st.worker, 1, "face", face, error);
            const auto candidate = nlohmann::json::parse(selector, nullptr, false);
            if (candidate.is_discarded() || !candidate.is_object() ||
                !candidate.contains("centroid") || !candidate["centroid"].is_array() ||
                candidate["centroid"].size() != 3) continue;
            const double z = candidate["centroid"][2].get<double>();
            if (z > topZ) { topZ = z; top = candidate; }
        }
        if (top.is_null()) { thicknessFail("Could not resolve the shell's open top face."); return; }
        auto shell = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "shell"}, {"name", "Deliberately thin 0.6 mm walls"},
                {"params", {{"thickness", dim(0.6)}}},
                {"refs", {{"remove", nlohmann::json::array({top})}}}}}}}));
        if (!shell.ok || shell.aicm_path.empty() || !st.loadDocMesh(shell.aicm_path, error)) {
            thicknessFail("Shell: " + shell.error_message + " " + error);
            return;
        }
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.ribbonTab = 13;  // Static, beside the FEA study launcher
        st.showRibbon = true;
        st.yaw = 35; st.pitch = 30; st.zoom = 1.0f;
        shot.step = 1;
        shot.settle = 8;
        return;
    }
    if (!st.evaluateDialogs || !st.renderer) {
        thicknessFail("No Evaluate tool or renderer for the active part.");
        return;
    }
    if (shot.step == 1) {
        if (!st.evaluateDialogs->handleCommand(st, "eval_thickness")) {
            thicknessFail("The thickness command was not handled.");
            return;
        }
        shot.step = 2;
        return;
    }
    if (shot.step == 2) {
        if (st.evaluateDialogs->analysisPending()) return;
        const auto& error = st.evaluateDialogs->analysisError();
        if (!error.empty()) { thicknessFail(error); return; }
        const auto& result = st.evaluateDialogs->analysisResult();
        if (!result.is_object() || !result.contains("min_thickness_mm") ||
            !result["min_thickness_mm"].is_number()) {
            thicknessFail("No measured thickness returned.");
            return;
        }
        float low = 0.0f, high = 0.0f;
        const auto& display = st.renderer->scalarDisplay();
        const bool range = st.renderer->scalarRange(low, high);
        const int regions = result.value("n_thin_regions", 0);
        shot.report["result"] = result;
        shot.report["legend"] = {
            {"on", st.legendOn}, {"colormap", st.colormapOn}, {"title", st.legendTitle},
            {"units", st.legendUnits}, {"min", st.legendMin}, {"max", st.legendMax},
            {"reversed", display.reversed}, {"fixed_range", display.fixedRange},
            {"renderer_min", low}, {"renderer_max", high}, {"thin_regions", regions}};
        std::printf("thickness: %s\n", shot.report["legend"].dump().c_str());
        std::fflush(stdout);
        const double minimum = result["min_thickness_mm"].get<double>();
        // The legend follows the user's unit system; the renderer range stays in mm.
        const bool inches = st.legendUnits == "in";
        const float toDisplay = inches ? 1.0f / 25.4f : 1.0f;
        if (!st.colormapOn || !st.legendOn || !display.reversed || !display.fixedRange ||
            !range || std::fabs(low - 1.0f) > 1e-5f || std::fabs(high - 3.0f) > 1e-5f ||
            (!inches && st.legendUnits != "mm") ||
            std::fabs(st.legendMin - low * toDisplay) > 1e-5f ||
            std::fabs(st.legendMax - high * toDisplay) > 1e-5f ||
            std::fabs(result.value("min_wall_mm", 0.0) - 1.0) > 1e-5 ||
            minimum < 0.45 || minimum > 0.75 || regions < 1 ||
            result.value("thin_area_mm2", 0.0) <= 0.0) {
            thicknessFail("Expected 0.6 mm thin walls and a fixed red-at-1 mm / blue-at-3 mm legend.");
            return;
        }
        shot.step = 3;
        shot.settle = 8;
        return;
    }
    shot.report["ok"] = true;
    shot.done = true;
}

bool thicknessShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath,
                           bool& breakLoop) {
    auto& shot = g_thickness;
    if (!shot.want) return false;
    ++st.frame;
    if (shot.done) {
        const std::string capture = shot.dir + (shot.failed ? "/thickness_FAILED.png" : "/thickness.png");
        writeBackbufferPng(capture.c_str(), dw, dh, screenshotPath);
        shot.report["capture"] = capture;
        std::ofstream out(shot.dir + "/thickness_report.json", std::ios::trunc);
        out << shot.report.dump(2) << '\n';
        out.close();
        std::printf("thickness: capture -> %s ok=%d\n", capture.c_str(), (int)!shot.failed);
        std::fflush(stdout);
        if (shot.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
    }
    swapScenarioFrame(st.win);
    breakLoop = shot.done;
    return true;
}

// ---------- hydraulics scenario (CHUDWARE_SHOT=hydraulics) ----------
// A fresh part (a base plate to carry the study) opens Simulate > Hydraulics and builds, through
// the panel's own button entry points (the same engine RPCs the agent tools call), a circuit of a
// reservoir, a gear pump, a relief valve, a 4/3 tandem-centre directional valve and a
// double-acting cylinder joined by six hoses (the pressure line is a three-way tee). The cylinder
// is sized (63/36 mm at 160 bar, applied to the component) and the pump's electric drive is
// sized. A 3 s transient then extends the cylinder against a 10 kN load after the valve shifts
// to "a" at 0.2 s: the rod must move. The BOM and the hose-to-piping handoff run next, and the
// circuit must come back from sim_study_list holding simulate, BOM, piping handoff and sizing.
// A second record then adopts the native cylinder_circuit template through the Start-card path
// and runs its included setup. Captures and hydraulics_report.json land in scratch/hydraulics_shots.
struct HydraulicsShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, sub = 0, settle = 0, captureWait = 0, idleFrames = 0;
    std::string dir, capture, queued;
    nlohmann::json report;
    double waitStart = 0.0, started = 0.0;
    bool view3d = false;
    SceneShotInput input;
    std::string placedId;
    nlohmann::json beforePosition;
};
static HydraulicsShot g_hyd;

static void hydFail(const std::string& code, const std::string& detail) {
    std::printf("hydraulics: FAILED [%s] %s\n", code.c_str(), detail.c_str());
    std::fflush(stdout);
    g_hyd.report["ok"] = false;
    g_hyd.report["failure"] = {{"code", code}, {"detail", detail}, {"step", g_hyd.step}};
    g_hyd.failed = true;
    g_hyd.done = true;
    g_hyd.queued.clear();
    g_hyd.capture = g_hyd.dir + "/hydraulics_FAILED.png";
}

void hydraulicsShotTick(AppState& st) {
    HydraulicsShot& H = g_hyd;
    if (!H.init) {
        H.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        H.view3d = mode && std::strcmp(mode, "hydraulics3d") == 0;
        H.want = st.shot && mode && (std::strcmp(mode, "hydraulics") == 0 || H.view3d);
        if (H.want) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            H.dir = std::string(repo ? repo : ".") + (H.view3d ? "/scratch/hydraulics3d_shots" : "/scratch/hydraulics_shots");
            std::error_code ec;
            std::filesystem::create_directories(H.dir, ec);
            H.report = {{"scenario", H.view3d ? "hydraulics3d" : "hydraulics"}, {"ok", false},
                        {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
            H.started = pipingNow();
        }
    }
    if (!H.want || H.done) return;
    if (H.view3d && pipingNow() - H.started > 600) {
        hydFail("scenario_timeout", "3D layout scenario exceeded 600 s"); return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    if (!H.capture.empty()) return;  // endFrame consumes it
    if (H.settle > 0) { --H.settle; return; }
    if (!H.queued.empty()) {
        H.capture = H.queued;
        H.queued.clear();
        return;
    }

    const int kSettle = 8;
    const double kTimeoutS = 300.0;
    auto shoot = [&](const char* name) {
        H.queued = H.dir + "/" + name;
        H.settle = kSettle * 2;
    };
    ui::SimManager* sm = st.simManager;
    if (H.step > 1 && !sm) {
        hydFail("no_sim_manager", "the part lost its Simulation manager");
        return;
    }
    // True while a panel request (or its study save) is still in flight.
    auto waiting = [&](const char* what) -> bool {
        if (!sm->hydraulic().busy() && !st.rpc.busy()) return false;
        if (pipingNow() - H.waitStart > kTimeoutS)
            hydFail(std::string(what) + "_timeout", "no answer after " + std::to_string((int)kTimeoutS) + " s");
        return true;
    };
    auto refused = [&](const char* what) -> bool {
        if (sm->hydraulic().lastError().empty()) return false;
        hydFail(std::string(what) + "_refused", sm->hydraulic().lastError());
        return true;
    };
    auto started = [&](bool ok, const char* what) {
        if (!ok) {
            hydFail(std::string(what) + "_not_started", sm->hydraulic().lastError());
            return;
        }
        H.waitStart = pipingNow();
    };
    auto id = [&](const char* name) { return sm->hydraulic().componentIdByName(name); };

    struct Comp {
        const char* type;
        const char* name;
        double x, y;
        nlohmann::json params;
    };
    static const std::vector<Comp> kComps = {
        {"reservoir", "Tank", 0.0, -150.0, {{"volume_l", 60.0}}},
        {"pump", "Pump", 0.0, 0.0,
         {{"pump_type", "gear"}, {"displacement_cc_rev", 16.0}, {"speed_rpm", 1450.0},
          {"vol_efficiency", 0.95}, {"mech_efficiency", 0.9}}},
        {"valve_relief", "Relief", 180.0, 0.0, {{"set_pressure_bar", 160.0}}},
        {"valve_directional", "DCV 4/3", 0.0, 160.0,
         {{"ways", 4}, {"positions", 3}, {"center_condition", "tandem"}, {"actuator", "solenoid"},
          {"response_ms", 30.0}}},
        {"cylinder_linear", "Lift cylinder", 0.0, 320.0,
         {{"actuator_type", "double_acting"}, {"bore_mm", 50.0}, {"rod_mm", 28.0},
          {"stroke_mm", 300.0}, {"piston_mass_kg", 5.0}}},
    };
    struct Hose {
        const char* net;
        std::vector<std::pair<const char*, const char*>> ends;  // component name, port
        double lengthMm, idMm, ratingBar;
    };
    static const std::vector<Hose> kHoses = {
        {"Pressure", {{"Pump", "P"}, {"Relief", "P"}, {"DCV 4/3", "P"}}, 800.0, 12.7, 280.0},
        {"Relief return", {{"Relief", "T"}, {"Tank", "T"}}, 600.0, 19.0, 40.0},
        {"Return", {{"DCV 4/3", "T"}, {"Tank", "T2"}}, 1200.0, 19.0, 40.0},
        {"Suction", {{"Tank", "S"}, {"Pump", "T"}}, 400.0, 25.4, 10.0},
        {"Cylinder A", {{"DCV 4/3", "A"}, {"Lift cylinder", "A"}}, 1500.0, 12.7, 280.0},
        {"Cylinder B", {{"DCV 4/3", "B"}, {"Lift cylinder", "B"}}, 1500.0, 12.7, 280.0},
    };

    switch (H.step) {
        case 0: {  // a part to carry the study: a 300 x 200 x 20 mm base plate
            std::string err;
            if (!st.docMirror.newPart(st.worker, err)) { hydFail("new_part", err); return; }
            st.clearViewportForNewDoc();
            st.addDocTab(false);
            if (H.view3d) {
                st.planesUserToggled = st.axesUserToggled = st.originUserToggled = true;
                for (auto& p : st.showPlane) p = false;
                for (const char* id : {"axis.x", "axis.y", "axis.z", "point.origin"}) st.hiddenFeatures.insert(id);
                H.settle = 3; ++H.step; return;
            }
            auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
            nlohmann::json ops = nlohmann::json::array();
            ops.push_back({{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Power unit base"},
                {"params", {{"length", dim(300.0)}, {"width", dim(200.0)}, {"height", dim(20.0)}}},
                {"centered", true}}}});
            auto r = st.docMirror.applyOps(st.worker, ops);
            if (!r.ok) { hydFail("base_plate", r.error_message); return; }
            if (r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)) {
                hydFail("base_plate_mesh", err.empty() ? "base plate returned no mesh" : err); return;
            }
            std::printf("hydraulics: base plate part (rev %d)\n", r.revision);
            std::fflush(stdout);
            H.settle = 3;
            H.idleFrames = 0;
            ++H.step;
            return;
        }
        case 1: {  // Simulate workspace, Hydraulics tab, New Circuit
            if (!sm) {
                if (++H.idleFrames > 120) hydFail("no_sim_manager", "the part has no Simulation manager");
                return;
            }
            if (st.rpc.busy()) return;
            st.activeWorkspace = AppState::Workspace::Simulate;
            st.leftPaneTab = AppState::LP_Simulation;
            st.showRibbon = true;
            st.showSimulationTools = true;
            sm->handleCommand(st, "sim_hyd_new");
            if (!sm->hydraulic().isOpen()) { hydFail("panel", "sim_hyd_new did not open the panel"); return; }
            H.waitStart = pipingNow();
            ++H.step;
            return;
        }
        case 2: {
            if (waiting("new_circuit")) return;
            if (refused("new_circuit")) return;
            if (!sm->hydraulic().circuit().is_object()) { hydFail("new_circuit", "no circuit after hydraulic_new"); return; }
            H.sub = 0;
            ++H.step;
            return;
        }
        case 3: {  // Add Component x5
            if (waiting("add_component")) return;
            if (refused("add_component")) return;
            if (H.sub < (int)kComps.size()) {
                const Comp& c = kComps[H.sub];
                sm->handleCommand(st, "sim_hyd_add");
                started(sm->hydraulic().addComponent(st, c.type, c.name, c.x, c.y, c.params), "add_component");
                ++H.sub;
                return;
            }
            const auto comps = sm->hydraulic().circuit().value("components", nlohmann::json::array());
            if (comps.size() != kComps.size()) {
                hydFail("components", "expected " + std::to_string(kComps.size()) + " components, got " +
                                          std::to_string(comps.size()));
                return;
            }
            for (const auto& c : kComps)
                if (id(c.name).empty()) { hydFail("component_missing", c.name); return; }
            std::printf("hydraulics: %zu components added\n", comps.size());
            std::fflush(stdout);
            sm->hydraulic().selectComponent3d(id("Relief"));
            shoot("hydraulics_01_components.png");
            H.sub = 0;
            ++H.step;
            return;
        }
        case 4: {  // Connect x6 (the pressure line is a three-way tee)
            if (waiting("connect")) return;
            if (refused("connect")) return;
            if (H.sub < (int)kHoses.size()) {
                const Hose& h = kHoses[H.sub];
                std::vector<std::pair<std::string, std::string>> ends;
                for (const auto& e : h.ends) ends.push_back({id(e.first), e.second});
                sm->handleCommand(st, "sim_hyd_hose");
                started(sm->hydraulic().addHose(st, h.net, ends, h.lengthMm, h.idMm, h.ratingBar), "connect");
                ++H.sub;
                return;
            }
            const auto hoses = sm->hydraulic().circuit().value("hoses", nlohmann::json::array());
            if (hoses.size() != kHoses.size()) {
                hydFail("hoses", "expected " + std::to_string(kHoses.size()) + " hoses, got " +
                                     std::to_string(hoses.size()));
                return;
            }
            for (const auto& h : hoses)
                if (!h.value("id_mm", 0.0) || !h.value("length_mm", 0.0)) {
                    hydFail("hose_geometry", "hose " + h.value("id", std::string("?")) + " lost its id_mm/length_mm");
                    return;
                }
            H.report["circuit"] = sm->hydraulic().circuit();
            std::printf("hydraulics: %zu hoses connected\n", hoses.size());
            std::fflush(stdout);
            shoot("hydraulics_02_circuit.png");
            ++H.step;
            return;
        }
        case 5:  // Size Cylinder: 63/36 mm at 160 bar, 300 mm stroke, 100 mm/s
            sm->handleCommand(st, "sim_hyd_size_cyl");
            sm->hydraulic().setCylinderInputs(id("Lift cylinder"), 63.0, 36.0, 160.0, 300.0, 100.0);
            started(sm->hydraulic().runSizeCylinder(st), "size_cylinder");
            ++H.step;
            return;
        case 6: {
            if (waiting("size_cylinder")) return;
            if (refused("size_cylinder")) return;
            const nlohmann::json& r = sm->hydraulic().cylinderResult();
            const double fkn = r.value("extend_force_kn", 0.0);
            std::printf("hydraulics: cylinder extend %.2f kN retract %.2f kN flow %.2f L/min\n", fkn,
                        r.value("retract_force_kn", 0.0), r.value("flow_extend_lpm", 0.0));
            std::fflush(stdout);
            H.report["cylinder_sizing"] = r;
            // 63 mm bore at 160 bar, 95 %: pi/4 * 0.063^2 * 160e5 * 0.95 = 47.4 kN.
            if (std::fabs(fkn - 47.37) > 0.5) { hydFail("cylinder_force", r.dump()); return; }
            if (!sm->hydraulic().applyCylinderSizing(st)) { hydFail("cylinder_apply", sm->hydraulic().lastError()); return; }
            const auto comps = sm->hydraulic().circuit().value("components", nlohmann::json::array());
            double bore = 0.0;
            for (const auto& c : comps)
                if (c.value("name", std::string()) == "Lift cylinder")
                    bore = c.value("params", nlohmann::json::object()).value("bore_mm", 0.0);
            if (std::fabs(bore - 63.0) > 1e-9) { hydFail("cylinder_apply", "bore_mm is " + std::to_string(bore)); return; }
            H.waitStart = pipingNow();
            shoot("hydraulics_03_cylinder.png");
            ++H.step;
            return;
        }
        case 7:  // Pump Drive for the gear pump (flow from its displacement, pressure = relief)
            if (waiting("apply_cylinder")) return;
            sm->handleCommand(st, "sim_hyd_drive");
            sm->hydraulic().setDriveFromPump(id("Pump"));
            started(sm->hydraulic().runPumpDrive(st), "pump_drive");
            ++H.step;
            return;
        case 8: {
            if (waiting("pump_drive")) return;
            if (refused("pump_drive")) return;
            const nlohmann::json& r = sm->hydraulic().driveResult();
            const double kw = r.value("motor_rating_kw", 0.0);
            std::printf("hydraulics: pump drive %.2f kW motor, %d poles, shaft %.2f kW\n", kw,
                        r.value("poles", 0), r.value("shaft_power_kw", 0.0));
            std::fflush(stdout);
            H.report["pump_drive"] = r;
            // 22.04 L/min at 160 bar = 5.88 kW hydraulic: the shaft and the rated motor exceed it.
            if (!(kw > r.value("shaft_power_kw", 0.0)) || !(r.value("shaft_power_kw", 0.0) > 5.8)) {
                hydFail("pump_drive_result", r.dump());
                return;
            }
            shoot("hydraulics_04_drive.png");
            ++H.step;
            return;
        }
        case 9: {  // Simulate 3 s: valve to "a" at 0.2 s, extending against 10 kN + 200 kg
            ui::HydraulicPanel& hp = sm->hydraulic();
            hp.clearSchedule();
            hp.addScheduleRow(0.0, id("DCV 4/3"), "center");
            hp.addScheduleRow(0.2, id("DCV 4/3"), "a");
            hp.setLoad(id("Lift cylinder"), 10000.0, 200.0);
            hp.setDuration(3.0);
            sm->handleCommand(st, "sim_hyd_simulate");
            if (!hp.busy()) { hydFail("simulate_not_started", hp.lastError()); return; }
            H.waitStart = pipingNow();
            H.sub = 0;
            ++H.step;
            return;
        }
        case 10: {
            if (waiting("simulate")) return;
            if (refused("simulate")) return;
            if (H.sub == 1) {  // second pass, after the schematic capture: the full-size plots
                sm->hydraulic().setCentralView(ui::HydraulicPanel::CentralView::Plots);
                if (!sm->centralViewActive()) { hydFail("central_plots", "the Plots view does not own the central view"); return; }
                shoot("hydraulics_05b_plots.png");
                H.sub = 0;
                ++H.step;
                return;
            }
            const nlohmann::json& r = sm->hydraulic().simulateResult();
            const auto t = r.value("time_s", nlohmann::json::array());
            const std::string cyl = id("Lift cylinder");
            const auto series = r.value("components", nlohmann::json::object())
                                    .value(cyl, nlohmann::json::object())
                                    .value("series", nlohmann::json::object());
            const auto pos = series.value("position_mm", nlohmann::json::array());
            double xmax = 0.0;
            for (const auto& v : pos)
                if (v.is_number()) xmax = std::max(xmax, v.get<double>());
            const auto summary = r.value("summary", nlohmann::json::object());
            std::printf("hydraulics: simulated %zu samples, cylinder max %.1f mm, peak %.1f bar\n", t.size(),
                        xmax, summary.value("peak_pressure_bar", 0.0));
            std::fflush(stdout);
            H.report["simulate_summary"] = summary;
            H.report["simulate_solver"] = r.value("solver", nlohmann::json::object());
            H.report["cylinder_max_position_mm"] = xmax;
            if (t.size() < 2 || pos.size() != t.size()) { hydFail("simulate_series", "missing time / position series"); return; }
            if (!(xmax > 10.0)) { hydFail("cylinder_did_not_extend", "max position " + std::to_string(xmax) + " mm"); return; }
            if (!summary.contains("peak_pressure_bar")) { hydFail("simulate_summary", summary.dump()); return; }
            if (H.view3d) {
                sm->handleCommand(st, "sim_hyd_view_3d");
                if (sm->centralViewActive() || sm->hydraulic().centralView() != ui::HydraulicPanel::CentralView::View3D) {
                    hydFail("central_3d", "3D Layout did not return the central view to the native viewport"); return;
                }
                H.report["checks"].push_back({{"name", "native_viewport_not_schematic"}, {"ok", true}});
                shoot("hydraulics3d_01_simulated.png");
                H.step = 20;
                return;
            }
            // Results in place: the full-size schematic first (node peaks on its nets), then the plots.
            sm->hydraulic().setCentralView(ui::HydraulicPanel::CentralView::Schematic);
            if (!sm->centralViewActive()) { hydFail("central_schematic", "the Schematic view does not own the central view"); return; }
            shoot("hydraulics_05a_schematic.png");
            H.sub = 1;
            return;
        }
        case 11:  // BOM
            sm->handleCommand(st, "sim_hyd_bom");
            started(sm->hydraulic().runBom(st), "bom");
            ++H.step;
            return;
        case 12: {
            if (waiting("bom")) return;
            if (refused("bom")) return;
            const auto lines = sm->hydraulic().bomResult().value("bom_lines", nlohmann::json::array());
            if (lines.size() != kComps.size()) { hydFail("bom_lines", sm->hydraulic().bomResult().dump()); return; }
            shoot("hydraulics_06_bom.png");
            ++H.step;
            return;
        }
        case 13:  // To Piping: every hose becomes a solved pipe run
            sm->handleCommand(st, "sim_hyd_piping");
            started(sm->hydraulic().runPipingHandoff(st), "piping_handoff");
            ++H.step;
            return;
        case 14: {
            if (waiting("piping_handoff")) return;
            if (refused("piping_handoff")) return;
            const nlohmann::json& r = sm->hydraulic().handoffResult();
            const auto runs = r.value("piping_doc", nlohmann::json::object()).value("runs", nlohmann::json::array());
            std::printf("hydraulics: piping handoff %zu runs, stage %s\n", runs.size(),
                        r.value("stage", std::string("?")).c_str());
            std::fflush(stdout);
            H.report["piping_handoff_stage"] = r.value("stage", std::string());
            if (runs.size() != kHoses.size()) { hydFail("piping_runs", "expected one run per hose"); return; }
            shoot("hydraulics_07_piping.png");
            ++H.step;
            return;
        }
        case 15: {  // the circuit and every result are a hydraulic_circuit study of the document
            if (waiting("study_save")) return;
            const std::string sid = sm->hydraulic().studyId();
            nlohmann::json res;
            std::string err;
            if (!st.worker.call("sim_study_list", {{"doc_id", st.docMirror.docId()}}, res, err, 15000) ||
                !res.is_object()) {
                hydFail("study_list", err);
                return;
            }
            nlohmann::json found;
            for (const auto& s : res.value("studies", nlohmann::json::array()))
                if (s.is_object() && s.value("id", std::string()) == sid) found = s;
            if (sid.empty() || !found.is_object() || found.value("type", std::string()) != "hydraulic_circuit") {
                hydFail("study_missing", "no hydraulic_circuit study '" + sid + "' in sim_study_list");
                return;
            }
            const auto results = found.value("results", nlohmann::json::object());
            for (const char* k : {"simulate", "bom", "piping_handoff", "sizing"})
                if (!results.contains(k)) {
                    hydFail("study_incomplete", std::string("persisted circuit lacks results.") + k);
                    return;
                }
            const auto sim = results["simulate"];
            if (!sim.is_object() || !sim.contains("summary") ||
                sim.value("time_s", nlohmann::json::array()).size() >
                    (std::size_t)ui::HydraulicPanel::kMaxStoredSamples) {
                hydFail("study_simulate", "persisted simulate lacks a summary or exceeds the sample cap");
                return;
            }
            const auto sizing = results["sizing"];
            if (!sizing.value("cylinders", nlohmann::json::object()).contains(id("Lift cylinder")) ||
                !sizing.value("drives", nlohmann::json::object()).contains(id("Pump"))) {
                hydFail("study_sizing", "persisted sizing lacks the cylinder or the pump drive: " + sizing.dump());
                return;
            }
            const auto params = found.value("params", nlohmann::json::object());
            if (params.value("circuit", nlohmann::json::object()).value("hoses", nlohmann::json::array()).size() !=
                    kHoses.size() ||
                params.value("valve_schedule", nlohmann::json::array()).size() != 2) {
                hydFail("study_params", "persisted params lack the circuit hoses or the valve schedule");
                return;
            }
            H.report["study_id"] = sid;
            std::printf("hydraulics: study %s persisted with simulate + bom + piping_handoff + sizing\n", sid.c_str());
            std::fflush(stdout);
            sm->hydraulic().openResults();
            sm->hydraulic().setCentralView(ui::HydraulicPanel::CentralView::Plots);
            H.queued = H.dir + "/hydraulics_08_final.png";
            H.settle = kSettle * 2;
            ++H.step;
            return;
        }
        case 16: {  // start a second record, then use the exact Start-card template adoption path
            if (waiting("study_save")) return;
            if (refused("study_save")) return;
            started(sm->hydraulic().newCircuit(st, "Cylinder template circuit"), "template_new");
            ++H.step;
            return;
        }
        case 17:
            if (waiting("template_new")) return;
            if (refused("template_new")) return;
            started(sm->hydraulic().applyTemplate(st, "cylinder_circuit"), "template_apply");
            ++H.step;
            return;
        case 18: {
            if (waiting("template_apply")) return;
            if (refused("template_apply")) return;
            auto& hp = sm->hydraulic();
            const auto setup = hp.simulationDefinition();
            if (hp.studyId().empty() || hp.studyId() == H.report.value("study_id", std::string()) ||
                hp.circuit().value("components", nlohmann::json::array()).empty() ||
                hp.circuit().value("hoses", nlohmann::json::array()).empty() ||
                setup.value("valve_schedule", nlohmann::json::array()).empty()) {
                hydFail("template_setup", "template did not create a second connected circuit with its schedule");
                return;
            }
            H.report["template_setup"] = setup;
            sm->handleCommand(st, "sim_hyd_simulate");
            if (!hp.busy()) { hydFail("template_run_not_started", hp.lastError()); return; }
            H.waitStart = pipingNow();
            ++H.step;
            return;
        }
        case 19: {
            if (waiting("template_simulate")) return;
            if (refused("template_simulate")) return;
            const auto& result = sm->hydraulic().simulateResult();
            if (!result.value("ok", false) || !result.contains("summary") ||
                result.value("time_s", nlohmann::json::array()).size() < 2) {
                hydFail("template_simulate", result.dump());
                return;
            }
            H.report["checks"].push_back({{"name", "cylinder_template_simulation"}, {"ok", true},
                {"study_id", sm->hydraulic().studyId()}, {"summary", result["summary"]}});
            H.report["ok"] = true;
            H.done = true;
            H.capture = H.dir + "/hydraulics_09_template.png";
            return;
        }
        case 20: {
            if (waiting("layout")) return;
            auto& hp = sm->hydraulic();
            H.placedId = id("Pump");
            for (const auto& c : hp.circuit()["components"]) if (c.value("id", std::string()) == H.placedId) {
                float p[3]; hp.componentPosition3d(c, p);
                H.beforePosition = {p[0], p[1], p[2]};
            }
            hp.selectComponent3d(H.placedId);
            hp.placementPlane = ui::simscene::Plane::XY;
            hp.placementGridMm = 10;
            hp.armPlacement3d(true);
            if (!hp.placing3d()) { hydFail("placement_not_armed", "pump placement tool did not arm"); return; }
            H.waitStart = pipingNow();
            ++H.step;
            return;
        }
        case 21: {
            const float world[3] = {120, 100, 0};
            ImVec2 p;
            if (!sceneShotPoint(st, world, p)) { hydFail("placement_projection", "plane point outside clear viewport"); return; }
            if (!H.input.click(p)) return;
            H.report["checks"].push_back({{"name", "real_plane_click"}, {"ok", true},
                {"world", {world[0], world[1], world[2]}}, {"screen", {p.x, p.y}}});
            H.waitStart = pipingNow(); ++H.step;
            return;
        }
        case 22: {
            if (waiting("placement_save")) return;
            auto& hp = sm->hydraulic();
            const auto pos = hp.layout3d().value(H.placedId, nlohmann::json());
            if (pos == H.beforePosition || !pos.is_array() || pos.size() != 3 ||
                std::fabs(pos[0].get<double>() - 120) > 0.1 ||
                std::fabs(pos[1].get<double>() - 100) > 0.1 || std::fabs(pos[2].get<double>()) > 0.1) {
                hydFail("placement_input", "real viewport click did not move pump: " + pos.dump()); return;
            }
            hp.armPlacement3d(false);
            nlohmann::json list, found; std::string error;
            if (!st.worker.call("sim_study_list", {{"doc_id", st.docMirror.docId()}}, list, error, 15000)) {
                hydFail("layout_study_list", error); return;
            }
            for (const auto& s : list.value("studies", nlohmann::json::array()))
                if (s.value("id", std::string()) == hp.studyId()) found = s;
            if (!found.is_object() || found.value("type", std::string()) != "hydraulic_circuit" ||
                found.value("params", nlohmann::json::object()).value("layout3d", nlohmann::json::object()).value(H.placedId, nlohmann::json()) != pos ||
                !found.value("results", nlohmann::json::object()).contains("simulate")) {
                hydFail("layout_not_persisted", found.dump()); return;
            }
            H.report["checks"].push_back({{"name", "real_click_layout_persisted"}, {"ok", true},
                {"before", H.beforePosition}, {"after", pos}, {"study_id", hp.studyId()}});
            shoot("hydraulics3d_02_placed.png");
            ++H.step;
            return;
        }
        case 23:
            H.report["ok"] = true; H.done = true;
            H.capture = H.dir + "/hydraulics3d_03_final.png";
            return;
        default:
            return;
    }
}

bool hydraulicsShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    HydraulicsShot& H = g_hyd;
    if (!H.want) return false;
    ++st.frame;
    // The 3D view frames the circuit with a timed tween, so fast frames can reach here before it ends.
    if (!H.capture.empty() && !ui::cameraAnimating() && (!st.rpc.busy() || ++H.captureWait > 600)) {
        std::error_code ec;
        std::filesystem::create_directories(H.dir, ec);
        if (H.view3d && !H.failed && H.capture.find("3d_01_") != std::string::npos) {
            std::vector<std::array<float, 3>> points;
            for (const auto& c : st.simManager->hydraulic().circuit()["components"]) {
                std::array<float, 3> p;
                st.simManager->hydraulic().componentPosition3d(c, p.data());
                points.push_back(p);
            }
            auto check = sceneShotPixels(st, points);
            check["name"] = "component_glyphs_visible";
            check["ok"] = check.value("ok", false) && check.value("visible_patches", 0) >= 2 && !st.hasDocMesh;
            check["has_doc_mesh"] = st.hasDocMesh;
            H.report["checks"].push_back(check);
            if (!check.value("ok", false)) hydFail("glyphs_invisible", check.dump());
        }
        const bool last = H.done || (!H.view3d && H.step >= 16);
        writeBackbufferPng(H.capture.c_str(), dw, dh, last ? screenshotPath : nullptr);
        std::printf("hydraulics: screenshot -> %s (%dx%d)\n", H.capture.c_str(), dw, dh);
        std::fflush(stdout);
        H.report["captures"].push_back(H.capture);
        H.capture.clear();
        H.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (H.done && H.capture.empty() && H.queued.empty()) {
        const std::string path = H.dir + (H.view3d ? "/hydraulics3d_report.json" : "/hydraulics_report.json");
        std::ofstream out(path, std::ios::trunc);
        out << H.report.dump(2) << '\n';
        out.close();
        std::printf("hydraulics: report -> %s ok=%d\n", path.c_str(), (int)H.report.value("ok", false));
        std::fflush(stdout);
        if (H.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// Empty-document drawing regression: all geometric edits begin as real viewport
// pointer/keyboard events; only the custom-K editor uses its canonical submitEdit API.
struct PipeDrawShot {
    bool init = false, want = false, done = false, failed = false;
    bool qualityCombo = false;
    int step = 0, settle = 0;
    double started = 0, stepStart = 0, cfdStart = 0, applyStart = 0, cfdDoneAt = 0;
    std::string dir, capture, queued, elbow;
    nlohmann::json report;
    SceneShotInput input;
    int sweepFrames = 0;
    float sweepZoom = 0, sweepRadius = 0;
    bool sweepStable = true;
    std::vector<std::string> planeRunIds;
    std::size_t planeElbows = 0;
};
static PipeDrawShot g_pd;

static void pipeDrawFail(const char* code, const std::string& detail) {
    auto& P = g_pd;
    P.done = P.failed = true; P.queued.clear(); P.report["ok"] = false;
    P.report["failure"] = {{"code", code}, {"detail", detail}, {"step", P.step}};
    P.report["items_at_failure"] = ui::audit::observedItems();
    P.capture = P.dir + "/pipedraw_FAILED.png";
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
    std::printf("pipedraw: FAILED [%s] %s\n", code, detail.c_str());
    std::fflush(stdout);
}

void pipeDrawTick(AppState& st) {
    auto& P = g_pd;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "pipedraw") == 0;
        if (P.want) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            P.dir = std::string(repo ? repo : ".") + "/scratch/pipedraw_shots";
            std::error_code ec; std::filesystem::create_directories(P.dir, ec);
            P.started = P.stepStart = pipingNow();
            P.step = -2;  // exercise large-document -> empty-document framing in one GUI session
            P.report = {{"scenario", "pipedraw"}, {"ok", false},
                {"checks", nlohmann::json::array()}, {"skipped", nlohmann::json::array()},
                {"captures", nlohmann::json::array()}, {"input", nlohmann::json::array()}};
        }
    }
    if (!P.want || P.done) return;
    ui::audit::observedItems();
    if (pipingNow() - P.started > 600 || pipingNow() - P.stepStart > (P.step == 27 ? 210 : 180)) {
        pipeDrawFail("timeout", "scenario/action exceeded its wall-clock deadline"); return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty()) return;
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) { P.capture = P.queued; P.queued.clear(); return; }
    auto next = [&](int step) { P.step = step; P.stepStart = pipingNow(); if (P.queued.empty()) P.settle = 3; };
    auto shoot = [&](const char* name) { P.queued = P.dir + "/" + name; P.settle = 16; };
    auto check = [&](const char* name, bool ok, const nlohmann::json& evidence) {
        P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
        if (!ok) pipeDrawFail(name, evidence.dump());
        return ok;
    };
    auto click = [&](const std::array<float, 3>& world) {
        ImVec2 p;
        if (!sceneShotPoint(st, world.data(), p)) {
            pipeDrawFail("projection", "chosen world point is outside the clear viewport"); return false;
        }
        if (!P.input.click(p)) return false;
        P.report["input"].push_back({{"kind", "viewport_click"}, {"world", world}, {"screen", {p.x, p.y}}});
        return true;
    };
    auto button = [&](const char* label) {
        if (P.input.phase > 0) return P.input.click(P.input.point);
        const auto* item = shotItem(label);
        if (!item) { shotScrollTo(label); return false; }
        return P.input.click(shotPoint(*item));
    };
    auto fieldButton = [&](const char* group, const char* field) {
        if (P.input.phase > 0) return P.input.click(P.input.point);
        const nlohmann::json* target = nullptr;
        for (const auto& item : ui::audit::observedItems()) {
            if (!item.value("enabled", true) || item.value("native_label", std::string()) != "##combo") continue;
            const auto name = item.value("window", std::string());
            if (name.find("SimulationManager") == std::string::npos) continue;
            const auto* window = ImGui::FindWindowByName(name.c_str());
            if (!window) continue;
            // kit::FieldGroup -> beginField(id) -> comboCore("##combo").
            // Match that exact scoped native ID, never another card's hidden combo.
            const auto groupId = ImHashStr(group, 0, window->ID);
            const auto fieldId = ImHashStr(field, 0, groupId);
            if (item.value("id", ImGuiID(0)) == ImHashStr("##combo", 0, fieldId)) {
                target = &item; break;
            }
        }
        if (!target) {
            const std::string seek = std::string("pipedraw_field_") + group + "_" + field;
            shotScrollTo(seek.c_str());
            return false;
        }
        if (!target->value("visible", false)) {
            shotScrollTo("##combo", (*target)["window"].get_ref<const std::string&>().c_str(), true);
            return false;
        }
        return P.input.click(shotPoint(*target));
    };
    auto* sm = st.simManager;
    if (P.step > 1 && !sm) { pipeDrawFail("manager", "Simulation manager missing"); return; }
    auto ready = [&]() {
        return sm && !st.rpc.busy() && !sm->piping().busy() && !sm->piping().editPending();
    };
    auto fittings = [&](const char* type) {
        auto out = nlohmann::json::array();
        for (const auto& f : sm->piping().network().value("fittings", nlohmann::json::array()))
            if (f.value("type", std::string()) == type) out.push_back(f);
        return out;
    };
    const std::array<float, 3> a{-300,-150,0}, b{300,-150,0}, c{300,250,0},
        d{300,250,300}, tee{0,-150,0}, end{0,-450,0};
    switch (P.step) {
    case -2: {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { pipeDrawFail("large_part", err); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
        auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Large framing regression fixture"},
                {"params", {{"length", dim(4000)}, {"width", dim(1650)}, {"height", dim(3063)}}},
                {"centered", true}}}}
        }));
        if (!result.ok || result.aicm_path.empty() || !st.loadDocMesh(result.aicm_path, err)) {
            pipeDrawFail("large_part_mesh", result.error_message.empty() ? err : result.error_message);
            return;
        }
        next(-1);
        P.settle = 12;
        break;
    }
    case -1:
        if (!check("large_document_framed", st.renderer->effectiveSceneRadius() > 1000,
                   {{"radius_mm", st.renderer->effectiveSceneRadius()}})) return;
        next(0);
        break;
    case 0: {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { pipeDrawFail("new_part", err); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        st.planesUserToggled = st.axesUserToggled = st.originUserToggled = true;
        for (auto& p : st.showPlane) p = false;
        for (const char* id : {"axis.x", "axis.y", "axis.z", "point.origin"}) st.hiddenFeatures.insert(id);
        st.yaw = 35; st.pitch = 35; st.zoom = 0.05f;
        st.pan[0] = 0; st.pan[1] = -50; st.pan[2] = 100;
        st.renderer->setOrthographic(true);
        next(1); return;
    }
    case 1:
        if (!sm || st.rpc.busy()) return;
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation; st.showSimulationTools = st.showRibbon = true;
        sm->handleCommand(st, "sim_piping_new");
        next(2); return;
    case 2:
        if (!ready()) return;
        if (!check("fresh_empty_document", !st.hasDocMesh &&
            sm->piping().network().value("runs", nlohmann::json::array()).empty(), {{"has_doc_mesh", st.hasDocMesh}})) return;
        if (!check("empty_document_drops_large_radius", st.renderer->effectiveSceneRadius() < 100,
                   {{"radius_mm", st.renderer->effectiveSceneRadius()}})) return;
        sm->handleCommand(st, "sim_piping_draw");
        sm->piping().drawSettings().plane = 0;
        sm->piping().drawSettings().autoPlane = false;
        sm->piping().drawSettings().gridMm = 50;
        if (!check("draw_command_armed", sm->piping().tool() == ui::PipingPanel::Tool::DrawRun, {})) return;
        shoot("pipedraw_00_empty.png"); next(3); return;
    case 3: if (click(a)) next(50); return;
    case 4: if (click(b)) next(5); return;
    case 5: if (click(c)) next(6); return;
    case 6: if (P.input.key(ImGuiKey_Enter)) next(7); return;
    case 7: {
        if (!ready()) return;
        const auto elbows = fittings("elbow");
        if (!check("l_run_and_elbow", sm->piping().network().value("runs", nlohmann::json::array()).size() == 1 &&
            elbows.size() == 1, sm->piping().network())) return;
        P.elbow = elbows[0].value("id", std::string());
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        shoot("pipedraw_01_l_run.png"); next(8); return;
    }
    case 8:
        sm->handleCommand(st, "sim_piping_draw");
        // Finish returns to Auto; this existing one-Tab riser begins explicitly on XY.
        sm->piping().drawSettings().plane = 0;
        sm->piping().drawSettings().autoPlane = false;
        if (click(c)) next(9); return;
    case 9:
        if (P.input.key(ImGuiKey_Tab)) next(10); return;
    case 10:
        if (!check("tab_switched_plane", sm->piping().drawSettings().plane == 1 &&
            !sm->piping().drawSettings().autoPlane, {})) return;
        if (click(d)) next(11); return;
    case 11: if (P.input.key(ImGuiKey_Enter)) next(12); return;
    case 12: {
        if (!ready()) return;
        const auto runs = sm->piping().network().value("runs", nlohmann::json::array());
        bool vertical = false;
        for (const auto& run : runs) {
            const auto path = run.value("path", nlohmann::json::array());
            if (path.size() != 2) continue;
            vertical |= std::fabs(path[0][0].get<double>() - 300) < 0.1 &&
                std::fabs(path[1][0].get<double>() - 300) < 0.1 &&
                std::fabs(path[0][1].get<double>() - 250) < 0.1 &&
                std::fabs(path[1][1].get<double>() - 250) < 0.1 &&
                std::fabs(path[0][2].get<double>()) < 0.1 &&
                std::fabs(path[1][2].get<double>() - 300) < 0.1;
        }
        if (!check("vertical_leg", runs.size() == 2 && vertical, sm->piping().network())) return;
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        shoot("pipedraw_02_riser.png"); next(13); return;
    }
    case 13:
        sm->handleCommand(st, "sim_piping_draw");
        if (P.input.key(ImGuiKey_Tab)) next(14); return;
    case 14: if (P.input.key(ImGuiKey_Tab)) next(15); return;
    case 15:
        // The new fourth Tab state is Auto, not XY. Choose XY for this branch explicitly.
        sm->piping().drawSettings().plane = 0;
        sm->piping().drawSettings().autoPlane = false;
        if (click(tee)) next(16); return;
    case 16: if (click(end)) next(17); return;
    case 17: if (P.input.key(ImGuiKey_Enter)) next(18); return;
    case 18:
        if (!ready()) return;
        if (!check("branch_tee_split", fittings("tee").size() == 1 &&
            sm->piping().network().value("runs", nlohmann::json::array()).size() == 4, sm->piping().network())) return;
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        shoot("pipedraw_03_branch.png"); next(19); return;
    case 19:
        sm->handleCommand(st, "sim_piping_fitting");
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        sm->piping().drawSettings().insertType = "valve";
        sm->piping().drawSettings().insertParams = {{"valve_type", "gate"}};
        next(195); return;
    case 195: {
        ImVec2 p;
        if (P.input.phase == 0 && !siFooterAction("Place fitting", p)) {
            shotScrollTo("Place fitting"); return;
        }
        if (P.input.click(P.input.phase == 0 ? p : P.input.point)) next(196);
        return;
    }
    case 196:
        if (!check("place_fitting_footer_armed", sm->piping().tool() == ui::PipingPanel::Tool::InsertFitting, {})) return;
        if (click({-150,-150,0})) next(20); return;
    case 20: {
        if (!ready()) return;
        const auto valves = fittings("valve");
        if (!check("gate_valve_attached", valves.size() == 1 && !valves[0].value("run_id", std::string()).empty() &&
            valves[0].value("params", nlohmann::json::object()).value("valve_type", std::string()) == "gate", valves)) return;
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        shoot("pipedraw_04_valve.png"); next(21); return;
    }
    case 21: {
        if (!ready()) return;
        nlohmann::json op = {{"op", "add_fitting"}, {"type", "custom"}, {"at", {150,-150,0}},
            {"params", {{"label", "Demo constant loss"}, {"k_model", {{"kind", "constant"}, {"K", 2.5}}}}}};
        if (!sm->piping().submitEdit(st, nlohmann::json::array({op}), "Custom fitting added")) {
            pipeDrawFail("custom_submit", sm->piping().lastError()); return;
        }
        next(22); return;
    }
    case 22: {
        if (!ready()) return;
        const auto custom = fittings("custom");
        if (!check("custom_constant_k", custom.size() == 1 &&
            custom[0].value("params", nlohmann::json::object()).value("k_model", nlohmann::json::object()) ==
                nlohmann::json{{"kind", "constant"}, {"K", 2.5}}, custom)) return;
        shoot("pipedraw_05_custom.png"); next(290); return;
    }
    // A second connected polyline changes planes without Enter/finish between points.
    // Keep it after the original run-count checks; its demand is at the new far endpoint.
    case 290:
        if (!ready()) return;
        P.planeRunIds.clear();
        for (const auto& run : sm->piping().network()["runs"])
            P.planeRunIds.push_back(run.value("id", std::string()));
        P.planeElbows = fittings("elbow").size();
        sm->handleCommand(st, "sim_piping_draw");
        sm->piping().drawSettings().plane = 0;
        sm->piping().drawSettings().autoPlane = false;
        sm->piping().drawSettings().planeOffsetMm = 300;
        next(291); return;
    case 291: if (click(d)) next(292); return;
    case 292:
        if (P.input.key(ImGuiKey_Tab)) {
            if (sm->piping().drawSettings().plane == 1 && !sm->piping().drawSettings().autoPlane)
                next(293);
        }
        return;
    case 293: if (click({300,250,500})) next(294); return;
    case 294:
        sm->piping().drawSettings().plane = 0;
        sm->piping().drawSettings().autoPlane = false;
        next(295); return;
    case 295: if (click({100,250,500})) next(296); return;
    case 296: if (P.input.key(ImGuiKey_Enter)) next(297); return;
    case 297: {
        if (!ready()) return;
        nlohmann::json committed = nlohmann::json::object();
        for (const auto& run : sm->piping().network()["runs"])
            if (std::find(P.planeRunIds.begin(), P.planeRunIds.end(), run.value("id", std::string())) == P.planeRunIds.end())
                committed = run;
        const auto path = committed.value("path", nlohmann::json::array());
        bool changedPlane = path.size() == 3;
        const double expected[3][3] = {{300,250,300}, {300,250,500}, {100,250,500}};
        if (changedPlane) for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k)
            changedPlane &= std::fabs(path[i][k].get<double>() - expected[i][k]) < 0.1;
        const auto elbows = fittings("elbow").size();
        if (!check("plane_switch_mid_run", changedPlane &&
            sm->piping().network()["runs"].size() == P.planeRunIds.size() + 1 &&
            elbows == P.planeElbows + 1,
            {{"run", committed}, {"elbows_before", P.planeElbows}, {"elbows_after", elbows},
             {"gesture", "XY start, Tab to XZ, vertical point, XY through last point, horizontal point, Enter"}})) return;
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        sm->piping().drawSettings().planeOffsetMm = 0;
        shoot("pipedraw_05b_plane_switch.png"); next(23); return;
    }
    case 23: {
        if (!ready()) return;
        nlohmann::json probe; std::string error;
        const bool called = st.worker.call("piping_fitting_k_cfd_status", {{"job_id", "pipedraw-availability-probe"}}, probe, error, 15000);
        if (!called || probe.value("reason", std::string()) != "unknown_job") {
            P.report["skipped"].push_back({{"step", "Quick CFD-K"}, {"status", "SKIP"},
                {"note", "Python CFD-K worker unavailable"}, {"response", probe}, {"error", error}});
            next(30); return;
        }
        // The plane-switch run leaves the Draw form up; the K editor lives on Fittings.
        sm->piping().setTool(st, ui::PipingPanel::Tool::None);
        sm->handleCommand(st, "sim_piping_fitting");
        sm->piping().selectFitting(st, P.elbow);
        next(24); return;
    }
    case 24:
        if (fieldButton("loss_fields", "source")) next(25); return;
    case 25:
        // A combo click that landed on a pre-reflow rect leaves no popup: reopen it.
        if (P.input.phase == 0 && !shotItem("From CFD", false) && pipingNow() - P.stepStart > 2.0) {
            next(24); return;
        }
        if (button("From CFD")) next(26); return;
    case 26:
        // fieldEnum uses segments when both quality options fit, otherwise ##combo.
        if (P.input.phase == 0) P.qualityCombo = shotItem("Quick", false) == nullptr;
        if (P.qualityCombo) {
            if (fieldButton("fitting_cfd_fields", "quality")) next(260);
        } else if (button("Quick")) next(261);
        return;
    case 260:
        if (P.input.phase == 0 && !shotItem("Quick", false) && pipingNow() - P.stepStart > 2.0) {
            next(26); return;
        }
        if (button("Quick")) next(261); return;
    case 261: {
        ImVec2 p;
        if (P.input.phase == 0 && !siFooterAction("Compute K from CFD", p)) return;
        if (P.input.click(P.input.phase == 0 ? p : P.input.point)) { P.cfdStart = pipingNow(); next(27); }
        return;
    }
    case 27: {
        if (pipingNow() - P.cfdStart > 180) {
            pipeDrawFail("cfd_timeout", sm->piping().fittingCfdState().dump()); return;
        }
        const auto cfd = sm->piping().fittingCfdState();
        const bool cfdDone = cfd.value("state", std::string()) == "done" && cfd.value("has_result", false);
        if (cfdDone && P.cfdDoneAt <= 0.0) P.cfdDoneAt = pipingNow();
        // The completion status line reflows the footer; let the layout settle before reading its rect.
        if (P.input.phase > 0 || (cfdDone && pipingNow() - P.cfdDoneAt > 0.5)) {
            ImVec2 p;
            if (P.input.phase == 0 && !siFooterAction("Apply CFD K to fitting", p)) return;
            if (P.input.click(P.input.phase == 0 ? p : P.input.point)) next(28);
            return;
        }
        // Rendered status text is also captured by the test-engine hooks.
        for (const auto& item : ui::audit::observedItems()) {
            if (!item.value("text_only", false)) continue;
            const auto label = item.value("label", std::string());
            if (label.find("engine_unavailable") != std::string::npos ||
                label.find("worker_unavailable") != std::string::npos ||
                label.find("No module named") != std::string::npos) {
                P.report["skipped"].push_back({{"step", "Quick CFD-K"}, {"status", "SKIP"}, {"note", label}});
                next(30); return;
            }
        }
        {
            const std::string state = cfd.value("state", std::string());
            if (state == "failed" || state == "refused") {
                pipeDrawFail("cfd_failed", cfd.dump()); return;
            }
        }
        return;
    }
    case 28: {
        if (!ready()) return;
        if (P.applyStart <= 0.0) P.applyStart = pipingNow();
        nlohmann::json elbow = nlohmann::json::object();
        for (const auto& f : fittings("elbow")) if (f.value("id", std::string()) == P.elbow) elbow = f;
        const bool applied = elbow.value("params", nlohmann::json::object())
            .value("k_model", nlohmann::json::object()).value("kind", std::string()) == "table";
        // The footer click is consumed on the next UI frame; give the edit time to land.
        if (!applied && pipingNow() - P.applyStart < 15.0) return;
        if (!check("cfd_table_applied", applied, {{"elbow", elbow}, {"cfd", sm->piping().fittingCfdState()},
                                                   {"error", sm->piping().lastError()}})) return;
        shoot("pipedraw_06_cfd_k.png"); next(30); return;
    }
    case 30: {
        if (!ready()) return;
        sm->handleCommand(st, "sim_piping_solve");
        auto setup = sm->piping().setupDefinition(ui::PipingPanel::Form::Solve);
        setup["boundary"] = nlohmann::json::array({{{"at", a}, {"pressure", 300.0}},
            {{"at", {100,250,500}}, {"demand_lps", 0.5}}, {{"at", end}, {"demand_lps", 0.3}}});
        setup["network_type"] = "liquid"; setup["fluid"] = {{"name", "water"}, {"T_C", 20}};
        std::string error;
        if (!sm->piping().configureSetup(st, ui::PipingPanel::Form::Solve, setup, error)) {
            pipeDrawFail("solve_setup", error); return;
        }
        next(31); return;
    }
    case 31:
        if (!ready()) return;
        if (!sm->piping().runSolve(st)) { pipeDrawFail("solve_start", sm->piping().lastError()); return; }
        next(32); return;
    case 32: {
        if (!ready()) return;
        const auto result = sm->piping().solveResult();
        if (!result.is_object()) { pipeDrawFail("solve_result", sm->piping().lastError()); return; }
        if (!check("solve_converged", result.value("converged", false), result)) return;
        double maxResidual = 0, supply = 0, demand = 0;
        for (const auto& node : result.value("nodes", nlohmann::json::array())) {
            double net = 0;
            const auto id = node.value("id", std::string());
            for (const auto& link : result.value("links", nlohmann::json::array())) {
                const double q = link.value("flow_m3h", 0.0);
                if (link.value("from", std::string()) == id) net -= q;
                if (link.value("to", std::string()) == id) net += q;
            }
            if (node.value("fixed", false)) supply -= net;
            else {
                const double sink = node.value("demand_m3h", 0.0);
                demand += sink; maxResidual = std::max(maxResidual, std::fabs(net - sink));
            }
        }
        if (!check("mass_balance", demand > 0 && maxResidual < 0.002 && std::fabs(supply-demand) < 0.002,
            {{"supply_m3h", supply}, {"demand_m3h", demand}, {"max_node_residual_m3h", maxResidual}})) return;
        next(33); return;
    }
    case 33: if (button("Pressure")) next(34); return;
    case 34:
        if (!check("pressure_colour", sm->piping().colorBy() == 1, {})) return;
        shoot("pipedraw_07_pressure.png"); next(35); return;
    case 35: {
        if (!ready()) return;
        nlohmann::json list, found = nlohmann::json::object(); std::string error;
        if (!st.worker.call("sim_study_list", {{"doc_id", st.docMirror.docId()}}, list, error, 15000)) {
            pipeDrawFail("study_list", error); return;
        }
        for (const auto& s : list.value("studies", nlohmann::json::array()))
            if (s.value("id", std::string()) == sm->piping().networkStudyId()) found = s;
        const auto persisted = found.value("params", nlohmann::json::object()).value("piping", nlohmann::json::object());
        if (!check("network_fittings_persisted", found.value("type", std::string()) == "piping_network" &&
            persisted.value("runs", nlohmann::json::array()) == sm->piping().network()["runs"] &&
            persisted.value("fittings", nlohmann::json::array()) == sm->piping().network()["fittings"] &&
            found.value("results", nlohmann::json::object()).contains("solve"), found)) return;
        P.report["ok"] = true; P.report["seconds"] = pipingNow() - P.started;
        P.done = true; P.capture = P.dir + "/pipedraw_08_final.png"; return;
    }
    // With exactly one draft point, exercise the full clear viewport rather than a
    // small cursor jiggle. Only pointer-position events are sent during this sweep.
    case 50:
        P.sweepZoom = st.zoom;
        P.sweepRadius = st.renderer->effectiveSceneRadius();
        P.sweepFrames = 0; P.sweepStable = true;
        P.report["zoom_sweep"] = nlohmann::json::array();
        next(51); return;
    case 51: {
        ImVec2 lo, hi;
        if (!ui::viewportClearRect(lo, hi)) { pipeDrawFail("zoom_sweep_viewport", "clear viewport unavailable"); return; }
        const float zoom = st.zoom, radius = st.renderer->effectiveSceneRadius();
        P.sweepStable &= std::fabs(zoom - P.sweepZoom) <= 1e-6f * std::max(std::fabs(P.sweepZoom), 1e-6f) &&
            std::fabs(radius - P.sweepRadius) <= 1e-6f * std::max(std::fabs(P.sweepRadius), 1e-6f);
        const float fractions[6][2] = {{0.1f,0.15f}, {0.9f,0.15f}, {0.1f,0.85f},
                                      {0.9f,0.85f}, {0.5f,0.25f}, {0.5f,0.75f}};
        const int position = P.sweepFrames / 2;
        const ImVec2 p(lo.x + (hi.x-lo.x)*fractions[position][0],
                       lo.y + (hi.y-lo.y)*fractions[position][1]);
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        P.report["zoom_sweep"].push_back({{"frame", st.frame}, {"screen", {p.x,p.y}},
            {"zoom", zoom}, {"scene_radius", radius}});
        if (++P.sweepFrames == 12) next(52);
        return;
    }
    case 52: {
        const float zoom = st.zoom, radius = st.renderer->effectiveSceneRadius();
        const bool stable = P.sweepStable &&
            std::fabs(zoom - P.sweepZoom) <= 1e-6f * std::max(std::fabs(P.sweepZoom), 1e-6f) &&
            std::fabs(radius - P.sweepRadius) <= 1e-6f * std::max(std::fabs(P.sweepRadius), 1e-6f);
        if (!check("zoom_stable_while_drawing", stable && P.sweepFrames >= 12,
            {{"pointer_positions", 6}, {"sweep_frames", P.sweepFrames}, {"relative_tolerance", 1e-6},
             {"zoom_before", P.sweepZoom}, {"zoom_after", zoom},
             {"scene_radius_before", P.sweepRadius}, {"scene_radius_after", radius}})) return;
        shoot("pipedraw_00b_zoom_stable.png"); next(4); return;
    }
    default: return;
    }
}

bool pipeDrawEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& P = g_pd;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        if (!P.failed && P.capture.find("01_l_run") != std::string::npos) {
            auto pixels = sceneShotPixels(st, {{-200,-150,0}, {100,-150,0}, {300,50,0}});
            pixels["name"] = "pipe_visible_without_document_mesh";
            pixels["has_doc_mesh"] = st.hasDocMesh;
            pixels["ok"] = pixels.value("ok", false) && !st.hasDocMesh;
            P.report["checks"].push_back(pixels);
            if (!pixels.value("ok", false)) pipeDrawFail("pipe_invisible", pixels.dump());
        }
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture); P.capture.clear();
    }
    std::ofstream out(P.dir + "/pipedraw_report.json", std::ios::trunc);
    out << P.report.dump(2) << '\n'; out.close();
    swapScenarioFrame(st.win);
    done = P.done;
    if (!out || (done && (P.failed || !P.report.value("ok", false)))) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}

}  // namespace scenario_detail
