#include "scenarios_internal.h"
#include "ui/feature_tree.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../renderer.h"
#include "../render/mesh_reference.h"
#include "../win_chrome.h"
#include "asm_panels.h"
#include "camera_anim.h"
#include "evaluate_dialogs.h"
#include "property_manager.h"
#include "doc_tabs.h"
#include "scad_editor.h"
#include "parts/parts_internal.h"
#include "sim_manager.h"
#include "sketch_mode.h"
#include "ui_audit.h"
#include "viewport_panel.h"
#include "layout.h"
#include "legend.h"
#include "metrics.h"
#include "sim/saved_result.h"
#include "sim/sim_scene.h"
#include "firmware/fw_workspace.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scenario_detail {

// ---------- saved-demo review scenario (CHUDWARE_SHOT=demoreview) ----------
// Proves a saved part shows every study it carries. $CHUDWARE_SHOT_DOC is copied to
// scratch/demoreview_shots/demo_copy.step+ and the COPY opens through the File > Open request pump
// (st.requestOpenPath) with the FeatureManager roll-up persisted (CHUDWARE_FM_COLLAPSED). The selected
// root is the source demo's folder (in memory only); opening the copy from outside it must leave the
// root and plmProjectPath() unchanged. Simulate > Piping then opens normally: the Simulation tree must
// list every saved study from its own refresh and its rail column must not be clipped (captured
// before any direct adoption). The part is captured fitted in iso; then every hydraulic_circuit record is
// opened as its Simulation-tree row click does (HydraulicPanel::openStudyNamed) and captured on its
// Results/Outcome page with the Schematic, Plots and 3D Layout central views; the piping_network
// record opens the same way (PipingPanel::openStudyNamed) and is captured on Solve > Results
// coloured by Pressure, then Pump drive, Spec > Results and BOM; the vessel and duct records are
// captured on their Results pages; the Simulation tree's study rows, then the Model workspace,
// close the run. Stored numbers are checked
// on the adopted panel state. Every capture is preceded by a ui::audit pass (left pane, viewport,
// floating) whose ID conflicts, clipped items and rendered status lines are reported per capture.
// Nothing is saved. Captures + demoreview_report.json land in scratch/demoreview_shots; a failure
// exits non-zero.
struct DemoReviewShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, captureWait = 0, shotNo = 0, auditStage = 0;
    size_t circuit = 0;
    int pipingRecords = 0;  // saved non-hydraulic study records (piping/vessel/duct rows)
    double started = 0.0, stepStart = 0.0;
    std::string dir, copy, capture, shotName;
    std::string root;  // selected working folder: the source demo's own folder
    nlohmann::json report, studies;
    std::vector<std::string> circuits;  // hydraulic_circuit record names, in document order
    std::string network, vessel, duct;  // piping_network / vessel / duct_system record names
};
static DemoReviewShot g_demo;

static void demoFail(const std::string& code, const std::string& detail) {
    auto& D = g_demo;
    std::printf("demoreview: FAILED [%s] %s\n", code.c_str(), detail.c_str());
    std::fflush(stdout);
    D.report["ok"] = false;
    D.report["failure"] = {{"code", code}, {"detail", detail}, {"step", D.step}};
    D.failed = D.done = true;
    D.capture = D.dir + "/demoreview_FAILED.png";
}

static bool demoCheck(const std::string& name, bool ok, const nlohmann::json& evidence) {
    g_demo.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) demoFail(name, evidence.dump());
    return ok;
}

static std::string demoSlug(const std::string& name) {
    std::string s;
    for (char c : name) {
        if (std::isalnum((unsigned char)c)) s += (char)std::tolower((unsigned char)c);
        else if (!s.empty() && s.back() != '_') s += '_';
    }
    while (!s.empty() && s.back() == '_') s.pop_back();
    return s;
}

// The audit that precedes every capture: ID conflicts, clipped items and the status lines the pane
// rendered (kit::inlineStatus is observable text; cards and chips are not).
static void demoAuditDone() {
    auto& D = g_demo;
    const nlohmann::json& res = ui::audit::lastResult();
    nlohmann::json overflows = nlohmann::json::array(), conflicts = nlohmann::json::array(),
                   status = nlohmann::json::array();
    for (const auto& o : res.value("overflows", nlohmann::json::array()))
        overflows.push_back({{"label", o.value("item_label", o.value("label", std::string()))},
                             {"window", o.value("window", std::string())},
                             {"overflow_px", o.value("overflow_px", 0.0)}});
    for (const auto& c : res.value("conflicts", nlohmann::json::array()))
        conflicts.push_back({{"label", c.value("item_label", c.value("label", std::string()))},
                             {"window", c.value("window", std::string())}, {"count", c.value("count", 0)}});
    for (const auto& item : ui::audit::observedItems())
        if (item.value("text_only", false) && item.value("visible", false) &&
            item["window"].get_ref<const std::string&>().find("LeftPane") != std::string::npos)
            status.push_back(item["label"]);
    const std::string file = std::filesystem::path(D.shotName).filename().string();
    std::printf("demoreview: %s conflicts=%zu overflows=%zu items_seen=%d\n", file.c_str(), conflicts.size(),
                overflows.size(), res.value("items_seen", 0));
    std::fflush(stdout);
    D.report["audits"].push_back({{"capture", D.shotName}, {"conflicts", conflicts}, {"overflows", overflows},
                                  {"pane_status", status}, {"items_seen", res.value("items_seen", 0)}});
}

constexpr int kDemoFinalStep = 43;

void demoReviewTick(AppState& st) {
    auto& D = g_demo;
    if (!D.init) {
        D.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        D.want = st.shot && mode && std::strcmp(mode, "demoreview") == 0;
        if (!D.want) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        D.dir = std::string(repo ? repo : ".") + "/scratch/demoreview_shots";
        D.copy = D.dir + "/demo_copy.step+";
        std::error_code ec;
        std::filesystem::create_directories(D.dir, ec);
        D.started = D.stepStart = pipingNow();
        D.report = {{"scenario", "demoreview"}, {"ok", false}, {"checks", nlohmann::json::array()},
                    {"audits", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
    }
    if (!D.want || D.done) return;
    ui::audit::observedItems();  // keeps item observation on while an audit records
    if (pipingNow() - D.started > 900 || pipingNow() - D.stepStart > 240) {
        demoFail("timeout", "scenario/step exceeded its wall-clock deadline"); return;
    }
    if (!st.workerStarted || st.frame < 5 || !D.capture.empty()) return;
    if (D.settle > 0) { --D.settle; return; }
    if (D.auditStage == 1) {
        ui::audit::AuditOptions o;
        o.regions = ui::audit::RegionLeftPane | ui::audit::RegionViewport | ui::audit::RegionFloating;
        if (!ui::audit::begin(std::filesystem::path(D.shotName).stem().string(), o)) {
            demoFail("audit", "ui::audit::begin refused"); return;
        }
        D.auditStage = 2;
        return;
    }
    if (D.auditStage == 2) {
        if (ui::audit::active()) return;  // the audit is recording; keep the state still
        D.auditStage = 0;
        demoAuditDone();
        if (D.failed) return;
        if (D.step == kDemoFinalStep) {  // the last capture ends the run (mirrored to --ui-screenshot)
            D.report["ok"] = true;
            D.done = true;
        }
        D.capture = D.shotName;
        return;
    }

    auto next = [&](int step) { D.step = step; D.stepStart = pipingNow(); };
    auto shoot = [&](const std::string& name) {
        char prefix[24];
        std::snprintf(prefix, sizeof prefix, "demoreview_%02d_", ++D.shotNo);
        D.shotName = D.dir + "/" + prefix + name + ".png";
        D.settle = 20;
        D.auditStage = 1;
    };
    auto check = demoCheck;
    // Iso orientation, scene fitted (zoom 1 = fit, pan reset), eased like the HUD presets.
    auto fitIso = [&] {
        static const float kZeroPan[3] = {0, 0, 0};
        ui::requestCameraAnimation(st, 35.0f, 30.0f, 1.0f, kZeroPan);
    };
    ui::SimManager* sm = st.simManager;
    auto idle = [&] {
        return sm && !st.rpc.busy() && !sm->hydraulic().busy() && !sm->piping().busy() &&
               !ui::cameraAnimating();
    };

    switch (D.step) {
    case 0: {  // copy the saved demo; open the COPY through the File > Open pump
        const char* doc = std::getenv("CHUDWARE_SHOT_DOC");
        if (!doc || !*doc) { demoFail("no_doc", "CHUDWARE_SHOT_DOC is not set"); return; }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(doc, ec)) {
            demoFail("doc_missing", std::string("CHUDWARE_SHOT_DOC does not exist: ") + doc); return;
        }
        std::filesystem::copy_file(doc, D.copy, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) { demoFail("copy", ec.message()); return; }
        D.report["source_doc"] = doc;
        D.report["opened_copy"] = D.copy;
        // The selected root is the SOURCE demo's folder; the copy lives outside it (scratch), so
        // opening it must not move the root. Assigned in memory only — the shot never saves
        // settings, so the user's persisted working folder is untouched.
        D.root = std::filesystem::path(doc).parent_path().string();
        st.workspaceDir = D.root;
        D.report["workspace_root"] = D.root;
        // Reproduce a persisted FeatureManager roll-up (config fm_collapsed:true): shot mode resets
        // the columns otherwise, and the rail workspaces must not inherit that collapse.
#ifdef _WIN32
        _putenv_s("CHUDWARE_FM_COLLAPSED", "1");
#else
        setenv("CHUDWARE_FM_COLLAPSED", "1", 1);
#endif
        st.requestOpenPath = D.copy;
        std::printf("demoreview: opening copy %s\n", D.copy.c_str());
        std::fflush(stdout);
        next(1);
        return;
    }
    case 1: {  // the copy is the active, meshed document
        const bool tabOk = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size() &&
            std::filesystem::path(st.docTabs[st.activeTab].path).filename() == "demo_copy.step+";
        if (!tabOk || !st.docMirror.hasDoc() || !st.hasDocMesh || !sm || st.rpc.busy()) return;
        if (!check("root_unchanged_by_outside_open",
                   st.workspaceDir == D.root && st.plmProjectPath() == D.root,
                   {{"root", D.root}, {"workspace_dir", st.workspaceDir},
                    {"plm_project_path", st.plmProjectPath()},
                    {"opened", st.docTabs[st.activeTab].path}}))
            return;
        st.activeWorkspace = AppState::Workspace::Model;
        st.leftPaneTab = AppState::LP_FeatureManager;
        fitIso();
        nlohmann::json list;
        std::string err;
        if (!st.worker.call("sim_study_list", {{"doc_id", st.docMirror.docId()}}, list, err, 15000) ||
            !list.is_object()) {
            demoFail("study_list", err); return;
        }
        nlohmann::json found = nlohmann::json::array();
        for (const auto& s : list.value("studies", nlohmann::json::array())) {
            if (!s.is_object()) continue;
            const std::string type = s.value("type", std::string()), name = s.value("name", std::string());
            const nlohmann::json results = s.value("results", nlohmann::json::object());
            nlohmann::json keys = nlohmann::json::array();
            for (const auto& kv : results.items()) keys.push_back(kv.key());
            found.push_back({{"id", s.value("id", std::string())}, {"type", type}, {"name", name},
                             {"results", keys}});
            if (type == "hydraulic_circuit") D.circuits.push_back(name);
            else if (type == "piping_network" && D.network.empty()) D.network = name;
            else if (type == "vessel" && D.vessel.empty()) D.vessel = name;
            else if (type == "duct_system" && D.duct.empty()) D.duct = name;
            D.studies[name] = s;
        }
        D.report["studies_found"] = found;
        std::printf("demoreview: %zu studies (%zu hydraulic circuits)\n", found.size(), D.circuits.size());
        std::fflush(stdout);
        if (!check("studies_found", D.circuits.size() == 2 && !D.network.empty() && !D.vessel.empty() &&
                       !D.duct.empty(), found)) return;
        // The Simulation tree is NOT refreshed here: the rows must come from the normal open path
        // (SimManager::drawTreeBody's own refresh), proven in step 3.
        D.pipingRecords = (int)found.size() - (int)D.circuits.size();
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.revealSimManager = true;
        st.ribbonTab = ui::kRibbonTabPiping;
        next(3);
        return;
    }
    case 3: {  // Simulate > Piping opened normally: the tree lists every saved study, unclipped
        if (!idle()) return;
        if (!check("simulation_tree_normal_open",
                   sm->hydraulic().studyCount() == (int)D.circuits.size() &&
                       sm->piping().studyCount() == D.pipingRecords,
                   {{"hydraulic_rows", sm->hydraulic().studyCount()},
                    {"piping_rows", sm->piping().studyCount()},
                    {"want_hydraulic", (int)D.circuits.size()}, {"want_piping", D.pipingRecords}}))
            return;
        const ImGuiWindow* w = ImGui::FindWindowByName("SimulationManager##LeftPane");
        const ui::OverlayBand& band = ui::overlayBand();
        const float bandH = band.maxY - band.minY;
        if (!check("simulation_column_not_clipped", w && w->Size.y > 0.5f * bandH,
                   {{"window_found", w != nullptr}, {"window_h", w ? w->Size.y : 0.0f},
                    {"band_h", bandH}}))
            return;
        shoot("simulate_tree_normal_open");
        next(4);
        return;
    }
    case 4:  // back to Model for the iso capture (its FeatureManager stays rolled up, as persisted)
        st.activeWorkspace = AppState::Workspace::Model;
        st.leftPaneTab = AppState::LP_FeatureManager;
        next(2);
        return;
    case 2:
        if (!idle()) return;
        shoot("model_iso");
        D.circuit = 0;
        next(10);
        return;

    // ---- Simulate > Hydraulics: every saved circuit -------------------------------------------
    case 10: {
        if (D.circuit >= D.circuits.size()) { next(20); return; }
        if (!idle()) return;
        const std::string& name = D.circuits[D.circuit];
        auto& hp = sm->hydraulic();
        if (!check("hyd_adopt_" + demoSlug(name), hp.openStudyNamed(st, name), {{"name", name}})) return;
        const std::string wantId = D.studies[name].value("id", std::string());
        if (!check("hyd_adopted_id_" + demoSlug(name), hp.studyId() == wantId,
                   {{"want", wantId}, {"got", hp.studyId()}})) return;
        hp.openResults(ui::HydraulicPanel::ResultPage::Outcome);
        hp.setCentralView(ui::HydraulicPanel::CentralView::Schematic);
        next(11);
        return;
    }
    case 11: {  // results present, numbers match the record, no error; schematic owns the view
        if (!idle()) return;
        auto& hp = sm->hydraulic();
        const std::string& name = D.circuits[D.circuit];
        const std::string slug = demoSlug(name);
        const auto& r = hp.simulateResult();
        const auto summary = r.is_object() ? r.value("summary", nlohmann::json::object()) : nlohmann::json::object();
        const size_t samples = r.is_object() ? r.value("time_s", nlohmann::json::array()).size() : 0;
        if (!check("hyd_results_" + slug, !summary.empty() && samples >= 2 && summary.contains("peak_pressure_bar"),
                   {{"samples", samples}, {"summary", summary}})) return;
        if (!check("hyd_no_error_" + slug, hp.lastError().empty(), {{"last_error", hp.lastError()}})) return;
        if (!check("hyd_schematic_" + slug, sm->centralViewActive(), {})) return;
        nlohmann::json numbers = {{"efficiency", summary.value("efficiency", 0.0)},
                                  {"peak_pressure_bar", summary.value("peak_pressure_bar", 0.0)}};
        if (name == "Test Stand Clamp Cylinder") {
            const double eff = summary.value("efficiency", 0.0);
            if (!check("hyd_metric_" + slug, std::fabs(eff - 0.199) < 0.001, numbers)) return;
        } else if (name == "Rotary Actuator Drive") {
            double rpm = 0.0;
            for (const auto& m : summary.value("motors", nlohmann::json::object()))
                rpm = m.value("steady_speed_rpm", 0.0);
            numbers["motor_steady_speed_rpm"] = rpm;
            if (!check("hyd_metric_" + slug, std::fabs(rpm - 261.7) < 0.1, numbers)) return;
        }
        D.report["hydraulic_numbers"][name] = numbers;
        shoot("hyd_" + slug + "_schematic");
        next(12);
        return;
    }
    case 12: {
        const std::string slug = demoSlug(D.circuits[D.circuit]);
        sm->hydraulic().setCentralView(ui::HydraulicPanel::CentralView::Plots);
        if (!check("hyd_plots_" + slug, sm->centralViewActive(), {})) return;
        shoot("hyd_" + slug + "_plots");
        next(13);
        return;
    }
    case 13: {  // 3D Layout: native viewport, hoses coloured by pressure from the stored run
        const std::string slug = demoSlug(D.circuits[D.circuit]);
        sm->handleCommand(st, "sim_hyd_view_3d");
        sm->hydraulic().openResults(ui::HydraulicPanel::ResultPage::Outcome);
        if (!check("hyd_3d_" + slug, !sm->centralViewActive() &&
                       sm->hydraulic().centralView() == ui::HydraulicPanel::CentralView::View3D, {})) return;
        next(14);
        return;
    }
    case 14: {
        if (!idle()) return;
        const std::string slug = demoSlug(D.circuits[D.circuit]);
        shoot("hyd_" + slug + "_3d");
        ++D.circuit;
        next(10);
        return;
    }

    // ---- Simulate > Piping: the network, then the vessel and the duct records -------------------
    case 20: {
        if (!idle()) return;
        sm->hydraulic().setCentralView(ui::HydraulicPanel::CentralView::View3D);
        sm->hydraulic().close();
        auto& pp = sm->piping();
        if (!check("pipe_adopt_network", pp.openStudyNamed(st, D.network), {{"name", D.network}})) return;
        if (!check("pipe_adopted_id", pp.networkStudyId() == D.studies[D.network].value("id", std::string()),
                   {{"got", pp.networkStudyId()}})) return;
        sm->handleCommand(st, "sim_piping_solve");
        pp.setPage(ui::PipingPanel::Form::Solve, 1);  // Results
        pp.setColorBy(1);                              // Colour pipes by: Pressure
        fitIso();
        next(21);
        return;
    }
    case 21: {
        if (!idle()) return;
        auto& pp = sm->piping();
        const auto& s = pp.solveResult();
        const auto links = s.is_object() ? s.value("links", nlohmann::json::array()) : nlohmann::json::array();
        if (!check("pipe_solve_results", s.is_object() && s.value("converged", false) && !links.empty(),
                   {{"converged", s.is_object() && s.value("converged", false)}, {"links", links.size()}})) return;
        if (!check("pipe_colour_pressure", pp.colorBy() == 1, {{"color_by", pp.colorBy()}})) return;
        if (!check("pipe_no_error", pp.lastError().empty(), {{"last_error", pp.lastError()}})) return;
        D.report["piping_numbers"]["solve_links"] = links.size();
        D.report["piping_numbers"]["solve_iterations"] = s.value("iterations", nlohmann::json());
        shoot("pipe_solve_pressure");
        next(22);
        return;
    }
    case 22: {
        auto& pp = sm->piping();
        if (!check("pipe_pump_drive", pp.pumpDrives().is_object() && !pp.pumpDrives().empty(),
                   {{"pump_drive", pp.pumpDrives()}})) return;
        pp.setPage(ui::PipingPanel::Form::Solve, 2);  // Pump drive
        shoot("pipe_pump_drive");
        next(23);
        return;
    }
    case 23: {
        auto& pp = sm->piping();
        sm->handleCommand(st, "sim_piping_spec");
        pp.setPage(ui::PipingPanel::Form::Spec, 1);  // Results
        const auto& s = pp.specResult();
        const auto runs = s.is_object() ? s.value("runs", nlohmann::json::array()) : nlohmann::json::array();
        if (!check("pipe_spec_results", !runs.empty(), {{"runs", runs.size()},
                   {"all_pass", s.is_object() ? s.value("all_pass", nlohmann::json()) : nlohmann::json()}})) return;
        D.report["piping_numbers"]["spec_runs"] = runs.size();
        D.report["piping_numbers"]["spec_all_pass"] = s.value("all_pass", nlohmann::json());
        shoot("pipe_spec");
        next(24);
        return;
    }
    case 24: {
        sm->handleCommand(st, "sim_piping_bom");
        const auto& b = sm->piping().bomResult();
        const auto items = b.is_object() ? b.value("items", nlohmann::json::array()) : nlohmann::json::array();
        if (!check("pipe_bom_results", !items.empty(), {{"items", items.size()}})) return;
        D.report["piping_numbers"]["bom_items"] = items.size();
        shoot("pipe_bom");
        next(32);
        return;
    }
    case 32:
        if (!idle()) return;
        if (!check("vessel_adopt", sm->piping().openStudyNamed(st, D.vessel), {{"name", D.vessel}})) return;
        next(33);
        return;
    case 33:
        if (!idle()) return;
        if (!check("vessel_no_error", sm->piping().lastError().empty(), {{"last_error", sm->piping().lastError()}})) return;
        shoot("vessel_" + demoSlug(D.vessel));
        next(34);
        return;
    case 34:
        if (!idle()) return;
        if (!check("duct_adopt", sm->piping().openStudyNamed(st, D.duct), {{"name", D.duct}})) return;
        next(35);
        return;
    case 35:
        if (!idle()) return;
        if (!check("duct_no_error", sm->piping().lastError().empty(), {{"last_error", sm->piping().lastError()}})) return;
        shoot("duct_" + demoSlug(D.duct));
        next(40);
        return;

    // ---- the Simulation tree lists every saved study; then the Model workspace ------------------
    case 40:
        if (!idle()) return;
        sm->piping().close();  // "Done": the pane returns to the study rows
        shoot("simulation_studies");
        next(41);
        return;
    case 41:
        st.activeWorkspace = AppState::Workspace::Model;
        st.shotWorkspacePin = -1;  // the shot pin restores the last non-Model workspace otherwise
        st.leftPaneTab = AppState::LP_FeatureManager;
        fitIso();
        next(42);
        return;
    case 42:
        if (!idle()) return;
        if (!check("model_workspace", st.activeWorkspace == AppState::Workspace::Model,
                   {{"workspace", (int)st.activeWorkspace}})) return;
        shoot("model_final");
        next(kDemoFinalStep);  // the audit branch above finishes the run with this capture
        return;
    default:
        return;
    }
}

bool demoReviewEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& D = g_demo;
    if (!D.want) return false;
    ++st.frame;
    if (!D.capture.empty() && (!st.rpc.busy() || ++D.captureWait > 600)) {
        std::error_code ec;
        std::filesystem::create_directories(D.dir, ec);
        writeBackbufferPng(D.capture.c_str(), dw, dh, D.done ? screenshotPath : nullptr);
        std::printf("demoreview: screenshot -> %s (%dx%d)\n", D.capture.c_str(), dw, dh);
        std::fflush(stdout);
        D.report["captures"].push_back(D.capture);
        D.capture.clear();
        D.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (D.done && D.capture.empty()) {
        const std::string path = D.dir + "/demoreview_report.json";
        D.report["seconds"] = pipingNow() - D.started;
        std::ofstream out(path, std::ios::trunc);
        out << D.report.dump(2) << '\n';
        out.close();
        std::printf("demoreview: report -> %s ok=%d\n", path.c_str(), (int)D.report.value("ok", false));
        std::fflush(stdout);
        if (D.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// ---------- CAD-file open scenario (CHUDWARE_SHOT=dwgopen) ----------
// Runtime smoke for any CAD import lane (here AutoCAD DWG/DXF ACIS solids). $CHUDWARE_SHOT_DOC is
// copied (extension kept) next to the --ui-screenshot path and the COPY opens through the File >
// Open request pump (st.requestOpenPath). Once the copy's tab is active and meshed and the async
// lane is idle, the report records every toast and [warn]/[err] log line the GUI received for the
// open (doc_open `warnings` arrive as Warn toasts + "[warn] [open]" lines; toasts stay visible in
// this shot), the world body list (asm_world_bodies names/bboxes joined with eval_mass volumes) and
// rendered-pixel evidence at the body centres. Captures: the fitted iso viewport + FeatureManager,
// then the document section and every collapsed FeatureManager row opened by real pointer clicks
// (a pointer shot: app.cpp ticks it after the platform backend). Fails by name when the document
// has no bodies or fewer than two solid bodies. Nothing is saved. Captures + dwgopen_report.json
// land beside the --ui-screenshot path (the last capture is mirrored to it); failure exits non-zero.
struct DwgOpenShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, captureWait = 0, shotNo = 0, auditStage = 0;
    int clickPhase = 0, clicks = 0, quiet = 0;
    bool docSection = false;  // the document section header was clicked open
    double started = 0.0, stepStart = 0.0;
    std::string dir, copy, capture, shotName;
    ImVec2 clickAt;
    std::vector<ImGuiID> clicked;
    std::vector<std::string> seenToasts, seenLog;
    nlohmann::json report;
};
static DwgOpenShot g_dwg;

static void dwgFail(const std::string& code, const nlohmann::json& evidence) {
    auto& D = g_dwg;
    std::printf("dwgopen: FAILED [%s] %s\n", code.c_str(), evidence.dump().c_str());
    std::fflush(stdout);
    D.report["ok"] = false;
    D.report["failure"] = {{"code", code}, {"evidence", evidence}, {"step", D.step}};
    D.failed = D.done = true;
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    D.capture = D.dir + "/dwgopen_FAILED.png";
}

static bool dwgCheck(const std::string& name, bool ok, const nlohmann::json& evidence) {
    g_dwg.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("dwgopen: %s %s\n", ok ? "PASS" : "FAIL", name.c_str());
    std::fflush(stdout);
    if (!ok) dwgFail(name, evidence);
    return ok;
}

// Every toast and every [warn]/[err] log line the GUI received since the open was requested.
// Toasts expire after a few seconds, so they are collected every frame, not at capture time.
static void dwgCollectMessages(AppState& st) {
    auto& D = g_dwg;
    static const char* kLevel[] = {"info", "success", "warn", "error"};
    {
        std::lock_guard<std::mutex> lk(st.toastsMtx);
        for (const auto& t : st.toasts) {
            const std::string key = std::string(kLevel[(int)t.level]) + "|" + t.msg;
            if (std::find(D.seenToasts.begin(), D.seenToasts.end(), key) != D.seenToasts.end()) continue;
            D.seenToasts.push_back(key);
            D.report["toasts"].push_back({{"level", kLevel[(int)t.level]}, {"msg", t.msg}});
        }
    }
    std::lock_guard<std::mutex> lk(st.logMtx);
    for (const auto& line : st.log) {
        if (line.rfind("[warn]", 0) != 0 && line.rfind("[err]", 0) != 0) continue;
        if (std::find(D.seenLog.begin(), D.seenLog.end(), line) != D.seenLog.end()) continue;
        D.seenLog.push_back(line);
        D.report["log_warnings"].push_back(line);
        if (line.rfind("[warn] [open] ", 0) == 0) D.report["open_warnings"].push_back(line.substr(14));
    }
}

// The FeatureManager rows the capture's audit saw: label + open state, visible rows only.
static nlohmann::json dwgTreeRows() {
    nlohmann::json rows = nlohmann::json::array();
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("visible", false) ||
            item["window"].get_ref<const std::string&>().find("FeatureManager##LeftPane") == std::string::npos)
            continue;
        const std::string& label = item["label"].get_ref<const std::string&>();
        if (label.empty()) continue;
        rows.push_back({{"label", label}, {"text_only", item.value("text_only", false)}, {"rect", item["rect"]},
                        {"window", item["window"]}, {"openable", item.value("openable", false)},
                        {"opened", item.value("opened", false)}});
    }
    return rows;
}

constexpr int kDwgFinalStep = 9;

void dwgOpenTick(AppState& st) {
    auto& D = g_dwg;
    if (!D.init) {
        D.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        D.want = st.shot && mode && std::strcmp(mode, "dwgopen") == 0;
        if (!D.want) return;
        // The open's warnings are toasts: this shot records and shows them (shot mode hides
        // toasts by default for capture hygiene).
        st.suppressToasts = false;
        D.started = D.stepStart = pipingNow();
        D.report = {{"scenario", "dwgopen"}, {"ok", false}, {"checks", nlohmann::json::array()},
                    {"toasts", nlohmann::json::array()}, {"log_warnings", nlohmann::json::array()},
                    {"open_warnings", nlohmann::json::array()}, {"audits", nlohmann::json::array()},
                    {"captures", nlohmann::json::array()}};
    }
    if (!D.want || D.done || D.dir.empty()) return;  // dir comes from --ui-screenshot (end frame)
    ui::audit::observedItems();  // keeps per-frame item observation on (pointer shot)
    if (D.step >= 1) dwgCollectMessages(st);
    if (pipingNow() - D.started > 900 || pipingNow() - D.stepStart > 600) {
        dwgFail("timeout", {{"seconds", pipingNow() - D.started}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !D.capture.empty()) return;
    if (D.settle > 0) { --D.settle; return; }
    if (D.auditStage == 1) {
        ui::audit::AuditOptions o;
        o.regions = ui::audit::RegionLeftPane | ui::audit::RegionViewport | ui::audit::RegionFloating;
        if (!ui::audit::begin(std::filesystem::path(D.shotName).stem().string(), o)) {
            dwgFail("audit", {{"detail", "ui::audit::begin refused"}}); return;
        }
        D.auditStage = 2;
        return;
    }
    if (D.auditStage == 2) {
        if (ui::audit::active()) return;  // the audit is recording; keep the state still
        D.auditStage = 0;
        const nlohmann::json& res = ui::audit::lastResult();
        D.report["audits"].push_back({{"capture", D.shotName},
                                      {"conflicts", res.value("conflicts", nlohmann::json::array()).size()},
                                      {"overflows", res.value("overflows", nlohmann::json::array()).size()},
                                      {"tree_rows", dwgTreeRows()}});
        if (D.step == kDwgFinalStep) {  // the last capture ends the run (mirrored to --ui-screenshot)
            // Evidence (not a gate): the Solid Bodies folder and its body rows as the tree drew them.
            nlohmann::json folder = nullptr, rows = nlohmann::json::array();
            for (const auto& row : D.report["audits"].back()["tree_rows"]) {
                const std::string& label = row["label"].get_ref<const std::string&>();
                if (label.rfind("Solid Bodies (", 0) == 0) folder = label.substr(0, label.find("##"));
                else if (label.rfind("Body", 0) == 0 && label.find("##body") != std::string::npos)
                    rows.push_back(label.substr(0, label.find("##")));
            }
            D.report["tree_solid_bodies_folder"] = folder;
            D.report["tree_body_rows"] = rows;
            D.report["ok"] = true;
            D.done = true;
        }
        D.capture = D.shotName;
        return;
    }

    auto next = [&](int step) { D.step = step; D.stepStart = pipingNow(); };
    auto shoot = [&](const std::string& name) {
        char prefix[24];
        std::snprintf(prefix, sizeof prefix, "dwgopen_%02d_", ++D.shotNo);
        D.shotName = D.dir + "/" + prefix + name + ".png";
        D.settle = 20;
        D.auditStage = 1;
    };
    auto idle = [&] { return !st.rpc.busy() && st.rebuildsInFlight == 0 && !ui::cameraAnimating(); };

    switch (D.step) {
    case 0: {  // copy the source file; open the COPY through the File > Open pump
        const char* doc = std::getenv("CHUDWARE_SHOT_DOC");
        if (!doc || !*doc) { dwgFail("no_doc", {{"detail", "CHUDWARE_SHOT_DOC is not set"}}); return; }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(doc, ec)) { dwgFail("doc_missing", {{"path", doc}}); return; }
        const std::filesystem::path src(doc);
        D.copy = D.dir + "/" + src.stem().string() + "_copy" + src.extension().string();
        std::filesystem::copy_file(src, D.copy, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) { dwgFail("copy", {{"detail", ec.message()}}); return; }
        D.report["source_doc"] = doc;
        D.report["opened_copy"] = D.copy;
        st.requestOpenPath = D.copy;
        std::printf("dwgopen: opening copy %s\n", D.copy.c_str());
        std::fflush(stdout);
        next(1);
        return;
    }
    case 1: {  // the copy is the active, meshed document and the async lane is idle
        const std::string want = std::filesystem::path(D.copy).filename().string();
        const bool tabOk = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size() &&
            std::filesystem::path(st.docTabs[st.activeTab].path).filename() == want;
        if (!tabOk || !st.docMirror.hasDoc() || !st.hasDocMesh || !idle()) return;
        const std::string docId = st.docMirror.docId();
        D.report["doc_id"] = docId;
        D.report["open_seconds"] = pipingNow() - D.stepStart;
        D.report["tab_title"] = st.docTabs[st.activeTab].title;
        D.report["renderer_bodies"] = (int)st.bodyVisible.size();
        nlohmann::json world, mass;
        std::string err;
        if (!st.worker.call("asm_world_bodies", {{"doc_id", docId}, {"explode", false}}, world, err, 60000) ||
            !world.is_object()) {
            dwgFail("world_bodies", {{"error", err}}); return;
        }
        std::string massErr;
        const bool massOk = st.worker.call("eval_mass", {{"doc_id", docId}}, mass, massErr, 60000) &&
                            mass.is_object();
        D.report["eval_mass"] = massOk ? mass : nlohmann::json{{"error", massErr}};
        // eval_mass explodes every compiled body into its solids (a solid-less body is one entry), in
        // the same compile order asm_world_bodies walks; join volumes onto the world list that way.
        nlohmann::json massBodies = nlohmann::json::array();
        if (massOk) {
            if (mass.contains("bodies") && mass["bodies"].is_array()) massBodies = mass["bodies"];
            else massBodies.push_back(mass);
        }
        size_t mi = 0;
        int solidBodies = 0, solids = 0;
        nlohmann::json bodies = nlohmann::json::array();
        std::vector<std::array<float, 3>> centres;
        for (const auto& b : world.value("bodies", nlohmann::json::array())) {
            if (!b.is_object()) continue;
            const auto ordinals = b.value("source_ordinals", nlohmann::json::array());
            const size_t n = ordinals.size();
            nlohmann::json row = {{"name", b.value("name", std::string())}, {"solids", n},
                                  {"bbox_size_mm", b.contains("bbox") && b["bbox"].is_object()
                                                       ? b["bbox"].value("size", nlohmann::json())
                                                       : nlohmann::json()}};
            double volume = 0.0, area = 0.0;
            bool surface = false, open = false;
            for (size_t k = 0; k < std::max<size_t>(n, 1) && mi < massBodies.size(); ++k, ++mi) {
                const auto& m = massBodies[mi];
                volume += m.value("volume_mm3", 0.0);
                area += m.value("area_mm2", 0.0);
                surface = surface || m.value("surface", false);
                open = open || !m.value("closed_solid", true);
            }
            row["volume_mm3"] = volume;
            if (area > 0.0) row["area_mm2"] = area;
            if (surface) row["surface"] = true;
            if (open) row["closed_solid"] = false;
            if (n > 0) { ++solidBodies; solids += (int)n; }
            if (b.contains("bbox") && b["bbox"].is_object()) {
                const auto lo = b["bbox"].value("min", nlohmann::json::array());
                const auto hi = b["bbox"].value("max", nlohmann::json::array());
                if (lo.size() == 3 && hi.size() == 3)
                    centres.push_back({(float)(0.5 * (lo[0].get<double>() + hi[0].get<double>())),
                                       (float)(0.5 * (lo[1].get<double>() + hi[1].get<double>())),
                                       (float)(0.5 * (lo[2].get<double>() + hi[2].get<double>()))});
            }
            bodies.push_back(std::move(row));
        }
        D.report["world_bodies"] = bodies;
        D.report["solid_bodies"] = solidBodies;
        D.report["solids"] = solids;
        D.report["body_centres"] = centres;
        std::printf("dwgopen: %zu world bodies (%d solid bodies, %d solids)\n", bodies.size(), solidBodies,
                    solids);
        std::fflush(stdout);
        if (!dwgCheck("bodies_present", !bodies.empty(), {{"world", world}})) return;
        if (!dwgCheck("at_least_two_solids", solidBodies >= 2, {{"world_bodies", bodies}})) return;
        st.activeWorkspace = AppState::Workspace::Model;
        st.leftPaneTab = AppState::LP_FeatureManager;
        static const float kZeroPan[3] = {0, 0, 0};
        ui::requestCameraAnimation(st, 35.0f, 30.0f, 1.0f, kZeroPan);  // fitted iso, eased like the HUD
        next(2);
        return;
    }
    case 2: {
        if (!idle()) return;
        std::vector<std::array<float, 3>> centres;
        for (const auto& c : D.report["body_centres"])
            centres.push_back({c[0].get<float>(), c[1].get<float>(), c[2].get<float>()});
        D.report["viewport_pixels"] = sceneShotPixels(st, centres);
        shoot("iso");
        next(3);
        return;
    }
    case 3: {  // expand the document section, then every collapsed FeatureManager row, by real clicks
        ImGuiIO& io = ImGui::GetIO();
        // Hover for two frames first: the section header's toggle allows overlap, and such an item
        // only takes a press once it was already the hovered item on the previous frame.
        if (D.clickPhase >= 1 && D.clickPhase <= 4) {
            io.AddMousePosEvent(D.clickAt.x, D.clickAt.y);
            if (D.clickPhase == 3) io.AddMouseButtonEvent(0, true);
            if (D.clickPhase == 4) io.AddMouseButtonEvent(0, false);
            ++D.clickPhase;
            return;
        }
        if (D.clickPhase >= 5 && D.clickPhase < 10) { ++D.clickPhase; return; }  // let the row open
        D.clickPhase = 0;
        if (!idle()) return;
        const nlohmann::json* target = nullptr;
        bool section = false;
        for (const auto& item : ui::audit::observedItems()) {
            if (!item.value("visible", false) || !item.value("enabled", true) ||
                item["window"].get_ref<const std::string&>().find("FeatureManager##LeftPane") == std::string::npos)
                continue;
            // The first section header is the document's (Solid Bodies folder, material...): a part
            // that opens with geometry seeds it collapsed. Its whole row is the toggle.
            if (!D.docSection && item["label"].get_ref<const std::string&>() == "##sec_toggle") {
                target = &item;
                section = true;
                break;
            }
            if (!D.docSection || !item.value("openable", false) || item.value("opened", false)) continue;
            const ImGuiID id = item.value("id", 0u);
            if (std::find(D.clicked.begin(), D.clicked.end(), id) != D.clicked.end()) continue;
            target = &item;
            break;
        }
        if (!target || D.clicks >= 32) {
            if (++D.quiet < 10) return;  // a just-opened row may reveal more collapsed rows
            D.report["expand_clicks"] = D.clicks;
            next(4);
            return;
        }
        D.quiet = 0;
        D.clicked.push_back(target->value("id", 0u));
        const auto& r = (*target)["rect"];
        // A tree row opens on its arrow at the row's left edge (a label click selects it).
        D.clickAt = section ? shotPoint(*target)
                            : ImVec2(r[0].get<float>() + ImGui::GetStyle().FramePadding.x + ImGui::GetFontSize() * 0.5f,
                                     0.5f * (r[1].get<float>() + r[3].get<float>()));
        D.report["expanded_rows"].push_back(
            {{"row", section ? nlohmann::json("document section") : (*target)["label"]},
             {"click", {D.clickAt.x, D.clickAt.y}}, {"rect", r}, {"window", (*target)["window"]}});
        D.docSection = true;
        io.AddMousePosEvent(D.clickAt.x, D.clickAt.y);
        ++D.clicks;
        D.clickPhase = 1;
        return;
    }
    case 4:
        if (!idle()) return;
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // no hover highlight in the capture
        shoot("tree_expanded");
        next(kDwgFinalStep);  // the audit branch above finishes the run with this capture
        return;
    default:
        return;
    }
}

bool dwgOpenEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& D = g_dwg;
    if (!D.want) return false;
    ++st.frame;
    if (D.dir.empty()) {
        const std::filesystem::path shot = screenshotPath && *screenshotPath ? screenshotPath : "";
        const char* repo = std::getenv("CHUDWARE_REPO");
        D.dir = shot.has_parent_path() ? shot.parent_path().string()
                                       : std::string(repo ? repo : ".") + "/scratch/dwgopen_shots";
        std::error_code ec;
        std::filesystem::create_directories(D.dir, ec);
    }
    if (!D.capture.empty() && (!st.rpc.busy() || ++D.captureWait > 600)) {
        writeBackbufferPng(D.capture.c_str(), dw, dh, D.done ? screenshotPath : nullptr);
        std::printf("dwgopen: screenshot -> %s (%dx%d)\n", D.capture.c_str(), dw, dh);
        std::fflush(stdout);
        D.report["captures"].push_back(D.capture);
        D.capture.clear();
        D.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (D.done && D.capture.empty()) {
        const std::string path = D.dir + "/dwgopen_report.json";
        D.report["seconds"] = pipingNow() - D.started;
        std::ofstream out(path, std::ios::trunc);
        out << D.report.dump(2) << '\n';
        out.close();
        std::printf("dwgopen: report -> %s ok=%d\n", path.c_str(), (int)D.report.value("ok", false));
        std::fflush(stdout);
        if (D.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// ---------- saved-document capture (CHUDWARE_SHOT=docshot) ----------
// Reproducible README/PR captures of a saved document: $CHUDWARE_SHOT_DOC opens in place through
// the File > Open pump (nothing is saved). Once its tab is active and meshed and the async lane
// is idle, the optional CHUDWARE_SHOT_HIDE (comma-separated assembly component names or ids) are
// hidden as the FeatureManager eye would, the camera takes CHUDWARE_SHOT_VIEW (iso [default],
// front, back, left, right, top, bottom, or "yaw,pitch[,zoom]" in degrees, zoom 1 = fit), and the
// window (FeatureManager + viewport, toasts suppressed) is written to --ui-screenshot. With
// CHUDWARE_SHOT_STUDY=<saved study id> the capture is that study's setup in Simulate, unsolved;
// CHUDWARE_SHOT_RESULTS=<field,field,...> also runs it and writes one capture per result field
// (a chunk name such as von_mises, "" = the default view) beside --ui-screenshot as
// <stem>_<field>.png. A first field "saved" is the Results page as the document was opened;
// "refused" is the page after a run that gave no result. A field may end in @<scale>, the drawn
// deformation. CHUDWARE_SHOT_REOPEN=1 then solves again, saves the document beside the original,
// opens that file, captures the study's Results page as <stem>_reopened.png and solves once
// more; a lost warning or a changed number on the way is a failure.
// CHUDWARE_SHOT_LEGEND=1 drags the legend to the top left and shrinks it with the mouse, captures
// <stem>_legend_moved.png and _legend_small.png and puts it back; turning the model fails.
// CHUDWARE_SHOT_EDIT_RUNNING=1 changes the setup during the run instead: its result must be
// discarded. Fails by name, exiting non-zero, when the document never loads or a hidden
// component does not exist.
struct DocShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    float yaw = 35, pitch = 30, zoom = 1;  // CHUDWARE_SHOT_VIEW target
    double started = 0.0;
    std::string doc;
    std::vector<std::string> results;  // CHUDWARE_SHOT_RESULTS still to capture
    std::string capture;               // file suffix of the capture due this frame
    std::string mismatch;              // captures whose colours disagree with the numbers
    bool reopened = false;             // CHUDWARE_SHOT_REOPEN: the saved copy is the document now
    nlohmann::json warnings;           // what the live result warned about
    int legendStep = 0;                // CHUDWARE_SHOT_LEGEND: the next mouse action
    ImVec2 legendMin, legendMax;       // the docked legend
    float legendYaw = 0.0f, legendPitch = 0.0f;
    std::string headline;              // and its numbers, which every later solve must repeat
    int reruns = 0;                    // solved again: at once, then after reopening
    bool edited = false;               // CHUDWARE_SHOT_EDIT_RUNNING: the setup changed during the run
};
static DocShot g_docshot;

static void docShotFail(const std::string& code, const std::string& detail) {
    std::printf("docshot: FAILED [%s] %s\n", code.c_str(), detail.c_str());
    std::fflush(stdout);
    g_docshot.failed = g_docshot.done = true;
}

// Compare the picture with the numbers: at a grid of points, the colour on screen must be the legend's
// colour for the value the probe reads there (a darker shade is allowed, that is lighting; pixels on
// drawn lines are not compared). "" when they agree, else what differs.
static std::string docShotColorCheck(AppState& st, const std::string& field) {
    float lo = 0.0f, hi = 1.0f;
    if (!st.renderer->scalarRange(lo, hi)) return "no colour range";
    const auto image = st.renderer->readRGBA();
    const int w = st.renderer->width(), h = st.renderer->height();
    const auto& cam = st.renderer->camera();
    const float aspect = (float)w / (float)h;
    auto step = [&](int x0, int y0, int x1, int y1) {  // largest channel difference of two pixels
        const unsigned char *a = &image[((size_t)y0 * w + x0) * 4], *b = &image[((size_t)y1 * w + x1) * 4];
        return std::max({std::abs(a[0] - b[0]), std::abs(a[1] - b[1]), std::abs(a[2] - b[2])});
    };
    int compared = 0, wrong = 0;
    float worst = 0.0f;
    std::vector<float> shades;
    for (int y = 3; y < h - 3; y += std::max(1, h / 90))
        for (int x = 3; x < w - 3; x += std::max(1, w / 120)) {
            int edge = 0;  // between neighbours: a line jumps, a field changes gradually
            for (int dy = -3; dy <= 3; ++dy)
                for (int dx = -3; dx < 3; ++dx)
                    edge = std::max({edge, step(x + dx, y + dy, x + dx + 1, y + dy),
                                     step(x + dy, y + dx, x + dy, y + dx + 1)});
            if (edge > 20) continue;
            const float nx = 2.0f * (x + 0.5f) / w - 1.0f - cam.proj.m[12];
            const float ny = 1.0f - 2.0f * (y + 0.5f) / h - cam.proj.m[13];
            const Vec3 at = cam.center + cam.right * (nx * cam.halfHeight * aspect) +
                            cam.up * (ny * cam.halfHeight) + cam.dir * (cam.radius * 5.0f);
            Vec3 point, shift;
            float value = 0.0f;
            if (!st.renderer->probeScalar(field, at, cam.dir * -1.0f, point, shift, value)) continue;
            float want[3];
            result_ramp::color(st.renderer->scalarDisplay(), value, lo, hi, want);
            const unsigned char* p = &image[((size_t)y * w + x) * 4];
            float dot = 0.0f, len = 0.0f, off = 0.0f;
            for (int k = 0; k < 3; ++k) { dot += want[k] * p[k] / 255.0f; len += want[k] * want[k]; }
            const float shade = dot / len;
            for (int k = 0; k < 3; ++k) off = std::max(off, std::fabs(p[k] / 255.0f - shade * want[k]));
            ++compared;
            shades.push_back(shade);
            worst = std::max(worst, off);
            wrong += off > 0.04f || shade < 0.6f || shade > 1.03f;
        }
    std::sort(shades.begin(), shades.end());
    std::printf("docshot: colour check %s: %d points, %d differ from the legend, worst channel %.3f, "
                "brightness %.2f to %.2f of the legend\n", field.c_str(), compared, wrong, worst,
                shades.empty() ? 0.0f : shades[shades.size() / 100],
                shades.empty() ? 0.0f : shades[shades.size() - 1 - shades.size() / 100]);
    std::fflush(stdout);
    // Flow lines can hide the surface; the reopen check is about the record, not the colours.
    if (compared < 50 && std::getenv("CHUDWARE_SHOT_REOPEN")) return {};
    if (compared < 50) return "only " + std::to_string(compared) + " points on the surface";
    return wrong * 50 > compared ? std::to_string(wrong) + " of " + std::to_string(compared) +
                                       " points differ from the legend" : std::string();
}

static std::vector<std::string> docShotList(const char* env) {
    std::vector<std::string> out;
    const char* v = std::getenv(env);
    std::string s = v ? v : "";
    size_t at = 0;
    while (at < s.size()) {
        size_t end = s.find(',', at);
        if (end == std::string::npos) end = s.size();
        if (end > at) out.push_back(s.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

// One mouse action on the result legend per call; false when all are done or one failed.
static bool docShotLegend(AppState& st) {
    auto& D = g_docshot;
    auto& io = ImGui::GetIO();
    ImVec2 lo, hi, view0, view1;
    if (!ui::legendRect(lo, hi) || !ui::viewportClearRect(view0, view1)) {
        docShotFail("legend", "no legend that takes the mouse");
        return false;
    }
    const float line = ImGui::GetTextLineHeight();
    const ImVec2 button(hi.x - line * 0.8f, lo.y + line * 0.8f);
    const auto press = [&](bool down) { io.AddMouseButtonEvent(ImGuiMouseButton_Left, down); };
    const auto near = [](ImVec2 a, ImVec2 b) { return std::fabs(a.x - b.x) + std::fabs(a.y - b.y) < 3.0f; };
    D.settle = 6;
    switch (D.legendStep++) {
    case 0:
        D.legendMin = lo;
        D.legendMax = hi;
        D.legendYaw = st.yaw;
        D.legendPitch = st.pitch;
        io.AddMousePosEvent(lo.x + line, hi.y - line);
        return true;
    case 1: press(true); return true;
    case 2: io.AddMousePosEvent(lo.x - line * 2.0f, hi.y - line * 3.0f); return true;
    case 3: io.AddMousePosEvent(view0.x + line, view0.y + line); return true;
    case 4: press(false); return true;
    case 5:
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        if (lo.x > view0.x + line * 2.0f || lo.y > view0.y + line * 2.0f) {
            docShotFail("legend", "the drag did not move it");
            return false;
        }
        D.capture = "legend_moved";
        D.step = 6;
        D.settle = 20;
        return true;
    case 6: io.AddMousePosEvent(button.x, button.y); return true;
    case 7: press(true); return true;
    case 8: press(false); return true;
    case 9:
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        if (hi.y - lo.y > line * 3.0f) {
            docShotFail("legend", "the button did not shrink it");
            return false;
        }
        D.capture = "legend_small";
        D.step = 6;
        D.settle = 20;
        return true;
    case 10: io.AddMousePosEvent(hi.x - line * 0.8f, (lo.y + hi.y) * 0.5f); return true;
    case 11: press(true); return true;
    case 12: press(false); return true;
    case 13: io.AddMousePosEvent(lo.x + line, hi.y - line); return true;
    case 14:
        for (bool down : {true, false, true, false}) press(down);
        D.settle = 12;
        return true;
    default:
        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        if (!near(lo, D.legendMin) || !near(hi, D.legendMax))
            docShotFail("legend", "it did not come back to its corner");
        else if (st.yaw != D.legendYaw || st.pitch != D.legendPitch)
            docShotFail("legend", "the model turned under the mouse");
        else
            std::printf("docshot: legend dragged, shrunk and put back\n");
        return false;
    }
}

void docShotTick(AppState& st) {
    auto& D = g_docshot;
    if (!D.init) {
        D.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        D.want = st.shot && mode && std::strcmp(mode, "docshot") == 0;
        if (!D.want) return;
        D.started = pipingNow();
        const char* doc = std::getenv("CHUDWARE_SHOT_DOC");
        std::error_code ec;
        if (!doc || !*doc) { docShotFail("no_doc", "CHUDWARE_SHOT_DOC is not set"); return; }
        if (!std::filesystem::is_regular_file(doc, ec)) { docShotFail("doc_missing", doc); return; }
        D.doc = std::filesystem::absolute(doc, ec).string();
    }
    if (!D.want || D.done) return;
    if (pipingNow() - D.started > 900) { docShotFail("timeout", D.doc); return; }
    if (!st.workerStarted || st.frame < 5) return;
    if (D.settle > 0) { --D.settle; return; }
    auto idle = [&] { return !st.rpc.busy() && st.rebuildsInFlight == 0 && !ui::cameraAnimating(); };
    switch (D.step) {
    case 0:
        st.requestOpenPath = D.doc;
        std::printf("docshot: opening %s\n", D.doc.c_str());
        std::fflush(stdout);
        D.step = 1;
        return;
    case 1: {  // the document is the active, meshed tab and the async lane is idle
        const std::string want = std::filesystem::path(D.doc).filename().string();
        const bool tabOk = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size() &&
            std::filesystem::path(st.docTabs[st.activeTab].path).filename() == want;
        if (!tabOk || !st.docMirror.hasDoc() || !st.hasDocMesh || !idle()) return;
        const nlohmann::json& tree = st.docMirror.tree();
        for (const auto& name : docShotList("CHUDWARE_SHOT_HIDE")) {
            std::string id;
            for (const auto& c : tree.value("components", nlohmann::json::array()))
                if (c.is_object() && (c.value("id", std::string()) == name || c.value("name", std::string()) == name))
                    id = c.value("id", std::string());
            if (id.empty()) { docShotFail("unknown_component", name); return; }
            st.setComponentHidden(id, true);
            std::printf("docshot: hid %s (%s)\n", name.c_str(), id.c_str());
        }
        if (const char* study = std::getenv("CHUDWARE_SHOT_STUDY"); study && *study) {
            if (!st.simManager || st.simManager->studyCount() == 0) return;  // studies still loading
            st.activeWorkspace = AppState::Workspace::Simulate;
            st.leftPaneTab = AppState::LP_Simulation;
            st.showSimulationTools = true;
            if (!st.simManager->selectStudyById(st, study)) { docShotFail("unknown_study", study); return; }
        }
        const char* view = std::getenv("CHUDWARE_SHOT_VIEW");
        const std::string v = view && *view ? view : "iso";
        static const struct { const char* name; float yaw, pitch; } kPresets[] = {
            {"iso", 35, 30}, {"front", 0, 0}, {"back", 180, 0}, {"left", -90, 0},
            {"right", 90, 0}, {"top", 0, 89.5f}, {"bottom", 0, -89.5f}};
        bool preset = false;
        for (const auto& p : kPresets)
            if (v == p.name) { D.yaw = p.yaw; D.pitch = p.pitch; D.zoom = 1; preset = true; }
        if (!preset && std::sscanf(v.c_str(), "%f,%f,%f", &D.yaw, &D.pitch, &D.zoom) < 2) {
            docShotFail("bad_view", v); return;
        }
        std::printf("docshot: view %s (yaw %.1f pitch %.1f zoom %.2f)\n", v.c_str(), D.yaw, D.pitch, D.zoom);
        std::fflush(stdout);
        D.step = 2;
        return;
    }
    case 2: {  // request the view once; the camera must hold it (a racing first-display fit too)
        if (!idle()) return;
        static const float kZeroPan[3] = {0, 0, 0};
        ui::requestCameraAnimation(st, D.yaw, D.pitch, D.zoom, kZeroPan);
        D.step = 3;
        D.settle = 30;
        return;
    }
    case 3: {
        if (!idle()) return;
        const float dyaw = std::fabs(std::remainder(st.yaw - D.yaw, 360.0f));
        if (dyaw > 0.1f || std::fabs(st.pitch - D.pitch) > 0.1f || std::fabs(st.zoom - D.zoom) > 1e-3f) {
            docShotFail("view_not_applied", "camera yaw " + std::to_string(st.yaw) + " pitch " +
                                                std::to_string(st.pitch) + " zoom " + std::to_string(st.zoom));
            return;
        }
        D.step = 4;
        return;
    }
    case 4:
        if (!idle()) return;
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);  // no hover highlight in the capture
        if (const char* fields = std::getenv("CHUDWARE_SHOT_RESULTS")) {
            if (D.reopened) {
                const auto kept = st.simManager->activeStudyDefinition().value("warnings", nlohmann::json());
                std::printf("docshot: %d warning(s) saved, %s after reopening\n", (int)D.warnings.size(),
                            kept == D.warnings ? "the same" : "NOT the same");
                if (kept != D.warnings) { docShotFail("warnings_lost", kept.dump()); return; }
                if (ui::savedresult::old(ui::savedresult::version(st.simManager->activeStudyDefinition()))) {
                    docShotFail("shown_as_old", "a result solved by this build came back without its version");
                    return;
                }
                if (st.legendOn || st.colormapOn) { docShotFail("stale_legend", st.legendTitle); return; }
                st.simManager->handleCommand(st, "sim_results");
                D.capture = "reopened";
                D.step = 6;
                D.settle = 10;
                return;
            }
            D.results = *fields ? docShotList("CHUDWARE_SHOT_RESULTS") : std::vector<std::string>{"default"};
            if (D.results.front() == "saved") {  // what the document shows before any solve
                D.results.erase(D.results.begin());
                st.simManager->handleCommand(st, "sim_results");
                D.capture = "saved";
                D.step = 6;
                D.settle = 10;
                return;
            }
            st.simManager->handleCommand(st, "sim_run");
            D.step = 5;
            D.settle = 10;
            return;
        }
        D.done = true;
        return;
    case 5: {  // solved: show each result field in turn
        if (D.capture == "saved") {
            D.capture.clear();
            D.settle = 10;
            st.simManager->handleCommand(st, "sim_run");
            return;
        }
        const auto run = st.simManager->runUi();
        if (std::getenv("CHUDWARE_SHOT_EDIT_RUNNING")) {  // a run whose setup really changed is no result
            auto study = st.simManager->activeStudyDefinition();
            if (run.running && !D.edited) {
                study["mesh_fineness"] = study.value("mesh_fineness", 0.5) * 0.8;
                nlohmann::json reply;
                std::string err;
                if (!st.worker.call("sim_study_edit", {{"doc_id", st.docMirror.docId()}, {"study_id", study["id"]},
                                                       {"study", study}}, reply, err)) {
                    docShotFail("edit_failed", err + reply.dump());
                    return;
                }
                st.simManager->refresh(st);
                D.edited = true;
                return;
            }
            if (run.running || !idle()) return;
            const std::string headline = study.value("result_summary", std::string());
            if (!D.edited || st.simManager->activeStudySolved() || headline.find("discarded") == std::string::npos)
                docShotFail("changed_setup_kept", headline);
            std::printf("docshot: setup changed during the run: %s\n", headline.c_str());
            D.done = true;
            return;
        }
        if (run.running || !idle()) return;
        // Solve once more at once and once after reopening: the old result must not be mistaken
        // for a changed setup.
        if (D.headline.empty())
            D.headline = st.simManager->activeStudyDefinition().value("result_summary", std::string());
        if (std::getenv("CHUDWARE_SHOT_REOPEN") && D.results.empty() &&
            (D.reopened ? D.reruns < 2 : D.reruns < 1 && st.simManager->activeStudySolved())) {
            ++D.reruns;
            D.settle = 10;
            st.simManager->handleCommand(st, "sim_run");
            return;
        }
        if (D.capture == "refused") { D.done = true; return; }
        if (!st.simManager->activeStudySolved() && !D.results.empty() && D.results.front() == "refused") {
            D.results.clear();
            D.capture = "refused";
            D.settle = 10;
            D.step = 6;
            return;
        }
        if (!st.simManager->activeStudySolved()) {
            docShotFail(D.reopened ? "solve_after_reopen_failed" : D.reruns ? "second_solve_failed" : "solve_failed",
                        saRunRefusal(st) + " " +
                            st.simManager->activeStudyDefinition().value("result_summary", std::string()));
            return;
        }
        if (D.reopened) {
            const auto study = st.simManager->activeStudyDefinition();
            const auto now = study.value("warnings", nlohmann::json());
            const std::string headline = study.value("result_summary", std::string());
            std::printf("docshot: solved %d times, the last time after reopening: %s\n", D.reruns + 1,
                        headline.c_str());
            if (now != D.warnings) docShotFail("warnings_differ", now.dump());
            if (headline != D.headline) docShotFail("numbers_differ", D.headline);
            D.done = true;
            return;
        }
        if (D.results.empty()) {
            if (!D.mismatch.empty()) docShotFail("result_plot", D.mismatch);
            if (!D.done && D.legendStep >= 0 && std::getenv("CHUDWARE_SHOT_LEGEND")) {
                if (docShotLegend(st)) return;
                D.legendStep = -1;
            }
            if (!D.done && std::getenv("CHUDWARE_SHOT_REOPEN")) {
                D.warnings = st.simManager->activeStudyDefinition().value("warnings", nlohmann::json());
                const std::filesystem::path from = D.doc;
                const std::string saved = (from.parent_path() / (from.stem().string() + "_saved.step+")).string();
                const std::string copy = (from.parent_path() / (from.stem().string() + "_reopened.step+")).string();
                nlohmann::json reply;
                std::string err;
                std::error_code ec;
                if (!st.simManager->flushPendingEdits(st, st.docMirror.docId()) ||
                    !st.worker.call("doc_save", {{"doc_id", st.docMirror.docId()}, {"path", saved}}, reply, err) ||
                    !std::filesystem::copy_file(saved, copy, std::filesystem::copy_options::overwrite_existing, ec)) {
                    docShotFail("save_failed", err + reply.dump() + ec.message());
                    return;
                }
                D.doc = copy;
                D.reopened = true;
                D.step = 0;
                return;
            }
            D.done = true;
            return;
        }
        std::string field = D.results.front();
        D.results.erase(D.results.begin());
        D.capture = field;
        const size_t at = field.find('@');
        const float scale = at == std::string::npos ? -1.0f : std::strtof(field.c_str() + at + 1, nullptr);
        field = field.substr(0, at);
        if (field != "default" && !st.simManager->showResultField(st, field)) {
            docShotFail("unknown_field", field);
            return;
        }
        if (scale >= 0.0f) st.renderer->setDeformScale(scale);
        static const float kZeroPan[3] = {0, 0, 0};
        ui::requestCameraAnimation(st, D.yaw, D.pitch, D.zoom, kZeroPan);
        D.settle = 30;
        D.step = 6;
        return;
    }
    case 6:
        if (!idle()) return;
        D.step = 7;  // docShotEndFrame writes this frame
        return;
    default:
        return;
    }
}

bool docShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& D = g_docshot;
    if (!D.want) return false;
    ++st.frame;
    breakLoop = false;
    if (D.step == 7) {
        std::filesystem::path out = screenshotPath && *screenshotPath ? screenshotPath : "docshot.png";
        out.replace_filename(out.stem().string() + "_" + D.capture + out.extension().string());
        writeBackbufferPng(out.string().c_str(), dw, dh, nullptr);
        std::printf("docshot: screenshot -> %s\n", out.string().c_str());
        if (st.colormapOn && st.docMeshHasScalar)
            if (const std::string why = docShotColorCheck(st, st.activeScalarField); !why.empty())
                D.mismatch += (D.mismatch.empty() ? "" : "; ") + D.capture + ": " + why;
        if (st.legendOn && !ui::legendWhole())
            D.mismatch += (D.mismatch.empty() ? "" : "; ") + D.capture + ": legend text is cut off or missing";
        std::fflush(stdout);
        D.step = 5;
    }
    if (D.done) {
        if (D.failed) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        const std::string out = screenshotPath && *screenshotPath ? screenshotPath : "docshot.png";
        if (std::getenv("CHUDWARE_SHOT_RESULTS")) {  // the captures are written already
            breakLoop = true;
            swapScenarioFrame(st.win);
            return true;
        }
        writeBackbufferPng(out.c_str(), dw, dh, nullptr);
        std::printf("docshot: screenshot -> %s (%dx%d) in %.1f s\n", out.c_str(), dw, dh, pipingNow() - D.started);
        std::fflush(stdout);
        breakLoop = true;
    }
    swapScenarioFrame(st.win);
    return true;
}

// ---------- exploded-view scenario (CHUDWARE_SHOT=explode) ----------
// Opens $CHUDWARE_SHOT_DOC (an assembly, opened in place: point it at a scratch copy) and the
// Exploded View form, drags the slider to 0.6 and releases, then eases to exploded and back with the
// Explode/Collapse buttons' animation path. Proves a slider drag slides parts on GPU
// body offsets with no engine round trip, that one release bakes the gesture (the baked mesh
// replaces the offsets), that a click on a step goes there, and that the camera framing never
// moves. Captures collapsed / drag preview / baked / exploded / one step / collapsed again plus
// explode_report.json beside --ui-screenshot;
// exits non-zero on failure. CHUDWARE_SHOT=docview stops after the collapsed capture (any document,
// parts too), with a 30-minute open allowance for large assemblies. CHUDWARE_SHOT=section works the
// Section View panel and arrow with the mouse instead and checks what the renderer cuts away.
struct ExplodeShot {
    bool init = false, want = false, done = false, failed = false, viewOnly = false, section = false;
    float cutAt = 0.0f;
    ImVec2 dragTo;
    SceneShotInput input;
    bool savedCollapse = false;
    int step = 0, settle = 0, captureWait = 0, shotNo = 0, row = 0;
    double started = 0.0, stepStart = 0.0;
    std::string dir, capture, pendingShot;
    Vec3 center0;
    SceneShotInput titleInput;
    nlohmann::json report;
};
static ExplodeShot g_explode;

static void explodeFail(const std::string& code, const nlohmann::json& evidence) {
    auto& E = g_explode;
    std::printf("explode: FAILED [%s] %s\n", code.c_str(), evidence.dump().c_str());
    std::fflush(stdout);
    E.report["ok"] = false;
    E.report["failure"] = {{"code", code}, {"evidence", evidence}, {"step", E.step}};
    E.failed = E.done = true;
    E.capture = E.dir + "/explode_FAILED.png";
}

void explodeTick(AppState& st) {
    auto& E = g_explode;
    if (!E.init) {
        E.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        E.viewOnly = st.shot && mode && std::strcmp(mode, "docview") == 0;
        E.section = st.shot && mode && std::strcmp(mode, "section") == 0;
        E.want = E.viewOnly || E.section || (st.shot && mode && std::strcmp(mode, "explode") == 0);
        if (!E.want) return;
        E.started = E.stepStart = pipingNow();
        E.report = {{"scenario", "explode"}, {"ok", false}, {"captures", nlohmann::json::array()},
                    {"checks", nlohmann::json::array()}};
    }
    if (!E.want || E.done || E.dir.empty() || !st.asmPanels || !st.renderer) return;
    const double stepLimit = E.viewOnly ? 1800 : 300;
    if (pipingNow() - E.started > 900 + (E.viewOnly ? 1800 : 0) || pipingNow() - E.stepStart > stepLimit) {
        explodeFail("timeout", {{"seconds", pipingNow() - E.started}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !E.capture.empty()) return;
    if (E.settle > 0) { --E.settle; return; }
    if (!E.pendingShot.empty()) {  // let the requested state render before capturing it
        E.capture = E.pendingShot;
        E.pendingShot.clear();
        return;
    }
    ui::AsmPanels& ap = *st.asmPanels;
    Renderer& r = *st.renderer;
    auto next = [&](int step) { E.step = step; E.stepStart = pipingNow(); };
    auto shoot = [&](const char* name) {
        char file[64];
        std::snprintf(file, sizeof file, "/explode_%02d_%s.png", ++E.shotNo, name);
        E.pendingShot = E.dir + file;
        E.settle = 15;
    };
    auto check = [&](const std::string& name, bool ok, const nlohmann::json& evidence) {
        E.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
        std::printf("explode: %s %s\n", ok ? "PASS" : "FAIL", name.c_str());
        std::fflush(stdout);
        if (!ok) explodeFail(name, evidence);
        return ok;
    };
    auto idle = [&] { return !st.rpc.busy() && st.rebuildsInFlight == 0 && !ui::cameraAnimating(); };
    auto settled = [&] { return idle() && !ap.explodeAnimating() && !r.hasBodyOffsets(); };
    auto centerJson = [&] {
        const Vec3 c = r.modelCenter();
        return nlohmann::json::array({c.x, c.y, c.z});
    };
    switch (E.step) {
    case 0: {
        const char* doc = std::getenv("CHUDWARE_SHOT_DOC");
        std::error_code ec;
        if (!doc || !*doc || !std::filesystem::is_regular_file(doc, ec)) {
            explodeFail("no_doc", {{"path", doc ? doc : ""}}); return;
        }
        E.report["doc"] = doc;
        st.requestOpenPath = doc;
        next(1);
        return;
    }
    case 1: {  // the assembly is active and meshed
        if (!st.docMirror.hasDoc() || !st.hasDocMesh || !idle()) return;
        // Native buttons must stay in order, with at least File, More
        // and a workspace selector before the caption's own hit span.
        if (E.viewOnly && st.hitLayout && st.hitLayout->controlsLeft > 0) {
            const auto& hit = *st.hitLayout;
            int end = 0;
            // File + More or four actions + project, followed by a picker or tabs.
            const int actions = hit.spanCount - 1;
            bool clear = actions == 3 || actions >= 6;
            for (int i = 0; i < hit.spanCount - 1; ++i) {
                const auto& span = hit.spans[i];
                clear = clear && end <= span.x0 && span.x0 < span.x1 && span.x1 <= hit.controlsLeft;
                end = span.x1;
            }
            if (!check("title_actions_before_caption", clear,
                       {{"actions", hit.spanCount - 1}, {"end", end}, {"caption", hit.controlsLeft}})) return;
        }
        st.yaw = 35.0f; st.pitch = 24.0f;
        E.center0 = r.modelCenter();
        E.report["center_collapsed"] = centerJson();
        shoot("collapsed");
        // The compact menu has exactly three native actions and a caption.
        const bool picker = st.hitLayout && st.hitLayout->controlsLeft > 0 && st.hitLayout->spanCount == 4;
        next(E.section ? 20 : !E.viewOnly ? 2 : (picker ? 94 : 90));
        return;
    }
    case 94: case 96: {
        const auto& hit = *st.hitLayout;
        const ImVec2 origin = ImGui::GetMainViewport()->Pos;
        const auto& chip = hit.spans[E.step == 94 ? 2 : 1];
        if (!E.titleInput.click({origin.x + (chip.x0 + chip.x1) * 0.5f,
                                 origin.y + hit.titleBarHeight * 0.5f})) return;
        if (!check(E.step == 94 ? "open_workspace_menu" : "open_more_menu", ImGui::IsPopupOpen(nullptr,
                   ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel), {})) return;
        next(E.step + 1);
        return;
    }
    case 95: case 97: {
        if (!E.titleInput.key(ImGuiKey_Escape)) return;
        if (!check(E.step == 95 ? "close_workspace_menu" : "close_more_menu", !ImGui::IsPopupOpen(nullptr,
                   ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel), {})) return;
        next(E.step == 95 ? 96 : 90);
        return;
    }
    case 90: {  // docview: check the unobstructed viewport after capture
        const float left = ui::overlayColumnEdge(0), right = ui::overlayColumnEdge(1);
        if (st.activeWorkspace == AppState::Workspace::Model && left >= 0.0f &&
            right - left > 2.0f * ui::metrics::viewportGutter()) {
            ImVec2 lo, hi;
            const bool framed = ui::viewportClearRect(lo, hi) && lo.x >= left && hi.x <= right;
            if (!check("model_between_columns", framed,
                       {{"left", left}, {"right", right}, {"view", {lo.x, hi.x}}})) return;
        }
        const auto* chat = ImGui::FindWindowByName("Copilot###AI");
        if (chat && chat->Active && chat->Size.x < ui::metrics::dockRightMin() &&
            chat->Size.x == chat->Size.y) {
            E.savedCollapse = st.settings.copilotCollapsed;
            next(91);
        } else next(93);
        return;
    }
    case 91: case 92: {
        const auto* chat = ImGui::FindWindowByName("Copilot###AI");
        if (!chat) { explodeFail("missing_chat", {}); return; }
        const ImVec2 p(chat->Pos.x + chat->Size.x - ui::metrics::px(18.0f),
                       chat->Pos.y + ui::metrics::px(16.0f));
        if (!E.input.click(p)) return;
        const bool open = chat->Size.x >= ui::metrics::dockRightMin();
        if (!check(E.step == 91 ? "expand_chat" : "restore_canvas",
                   open == (E.step == 91) && E.savedCollapse == st.settings.copilotCollapsed,
                   {{"width", chat->Size.x}, {"height", chat->Size.y}})) return;
        next(E.step + 1);
        return;
    }
    case 93: {
        E.report["feature_status"] = st.docMirror.featureStatus();
        E.report["ok"] = true;
        E.done = true;
        return;
    }
    // ---- section view ----
    case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30:
        break;  // below
    case 2:
        ap.handleCommand(st, "asm_explode");
        next(3);
        return;
    case 3: {  // vectors arrived; drag the slider to 0.6 (GPU preview, no engine call)
        if (!idle()) return;
        if (!check("vectors", ap.explodeComponentCount() > 0,
                   {{"components", ap.explodeComponentCount()}})) return;
        E.report["components"] = ap.explodeComponentCount();
        E.report["stages"] = ap.explodeStageCount();
        E.report["mesh_generation_before"] = r.meshGeneration();
        ap.previewExplode(0.6f);
        next(4);
        return;
    }
    case 4: {  // mid-drag: GPU offsets live, no engine call, picking held off
        if (!r.hasBodyOffsets()) return;
        if (!check("gpu_drag_without_rpc", !st.rpc.busy(), {{"rpc_busy", st.rpc.busy()}})) return;
        shoot("drag_preview_060");
        next(5);
        return;
    }
    case 5:  // release: one bake for the whole gesture
        ap.releaseExplode(st);
        next(6);
        return;
    case 6: {  // settled: the baked mesh replaced the offsets and framing never moved
        if (!settled()) return;
        const Vec3 c = r.modelCenter();
        E.report["center_after_release"] = centerJson();
        if (!check("baked_mesh_uploaded",
                   r.meshGeneration() != E.report["mesh_generation_before"].get<uint64_t>(),
                   {{"generation", r.meshGeneration()}})) return;
        if (!check("framing_held", c.x == E.center0.x && c.y == E.center0.y && c.z == E.center0.z,
                   {{"before", E.report["center_collapsed"]},
                    {"after", E.report["center_after_release"]}}))
            return;
        shoot("baked_060");
        next(7);
        return;
    }
    case 7:
        ap.animateExplodeTo(st, 1.0f);
        next(8);
        return;
    case 8:
        if (!settled()) return;
        shoot("exploded");
        next(12);
        return;
    case 12: {  // a click on a step goes there, and pointing at it lights its parts up
        const Vec3 row = ap.explodeRowPoint();
        if (E.input.phase == 0) E.row = ap.explodeRowStep();
        if (!E.input.click({row.x, row.y})) return;
        next(13);
        return;
    }
    case 13:
        if (!settled()) return;
        if (!check("click_goes_to_step",
                   std::fabs(ap.explodeShown() * ap.explodeStageCount() - (E.row + 1)) < 1e-3f,
                   {{"shown", ap.explodeShown()}, {"step", E.row + 1}, {"stages", ap.explodeStageCount()}})) return;
        shoot("one_step");
        next(9);
        return;
    case 9:
        ap.animateExplodeTo(st, 0.0f);
        next(10);
        return;
    case 10: {
        if (!settled()) return;
        const Vec3 c = r.modelCenter();
        if (!check("framing_held_collapsed",
                   c.x == E.center0.x && c.y == E.center0.y && c.z == E.center0.z,
                   {{"after", centerJson()}})) return;
        shoot("collapsed_again");
        next(11);
        return;
    }
    case 11:
        E.report["ok"] = true;
        E.done = true;
        return;
    default:
        return;
    }

    // Section view: every step presses what a user would press.
    const ImGuiWindow* panel = ImGui::FindWindowByName("Section View###section_view");
    const bool shown = panel && panel->Active && !panel->Hidden;
    float normals[3][3] = {}, offsets[3] = {};
    const int cuts = r.sectionClip(normals, offsets);
    Vec3 lo, hi;
    r.modelBounds(lo, hi);
    const auto evidence = [&] {
        return nlohmann::json{{"cuts", cuts}, {"normals", normals}, {"offsets", offsets},
                              {"lo", {lo.x, lo.y, lo.z}}, {"hi", {hi.x, hi.y, hi.z}}, {"panel", shown}};
    };
    auto rectOf = [&](const char* label, ImRect& out) {
        for (const auto& item : ui::audit::observedItems())
            if (item.value("visible", false) && item.value("label", std::string()) == label &&
                item.value("window", std::string()).find("section_view") != std::string::npos) {
                out = ImRect(item["rect"][0], item["rect"][1], item["rect"][2], item["rect"][3]);
                return true;
            }
        return false;
    };
    auto drag = [&](ImVec2 from, ImVec2 to) {
        auto& io = ImGui::GetIO();
        const int phase = E.input.phase++;
        if (phase == 0) { E.input.point = from; E.cutAt = offsets[0]; E.dragTo = to; }
        const float t = std::clamp((phase - 2) / 8.0f, 0.0f, 1.0f);
        io.AddMousePosEvent(E.input.point.x + (E.dragTo.x - E.input.point.x) * t,
                            E.input.point.y + (E.dragTo.y - E.input.point.y) * t);
        if (phase == 2) io.AddMouseButtonEvent(0, true);
        if (phase == 12) io.AddMouseButtonEvent(0, false);
        if (phase < 16) return false;
        E.input.phase = 0;
        return true;
    };
    const float pad = ui::metrics::px(12.0f), frame = ImGui::GetFrameHeight();
    auto titleButton = [&](int fromRight) {
        return ImVec2(panel->Pos.x + panel->Size.x - pad - frame * (fromRight + 0.5f),
                      panel->Pos.y + ui::metrics::px(9.0f) + frame * 0.5f);
    };
    ImRect at;
    switch (E.step) {
    case 20:
        ui::toggleSectionView(st);
        ui::audit::observedItems();  // the first call arms them
        shoot("section_open");
        next(21);
        return;
    case 21: {
        const float left = ui::overlayColumnEdge(0), right = ui::overlayColumnEdge(1);
        if (!check("panel_clear_of_columns", shown && panel->Pos.x >= left &&
                       (right <= 0.0f || panel->Pos.x + panel->Size.x <= right),
                   {{"left", left}, {"right", right}, {"panel", shown ? panel->Pos.x : -1.0f},
                    {"width", shown ? panel->Size.x : 0.0f}})) return;
        const Vec3 d = r.camera().dir;
        if (!check("cut_faces_viewer", cuts == 1 && normals[0][0] * d.x + normals[0][1] * d.y +
                                                        normals[0][2] * d.z > 0.0f, evidence())) return;
        next(22);
        return;
    }
    case 22:
        if (E.input.phase == 0 && !rectOf("Top", at)) { explodeFail("no_top_button", evidence()); return; }
        if (!E.input.click(at.GetCenter())) return;
        if (!check("top_plane", cuts == 1 && std::fabs(normals[0][2]) > 0.99f, evidence())) return;
        next(23);
        return;
    case 23: {  // the slider's row is the one under the Flip button
        if (E.input.phase == 0 && !rectOf("Flip", at)) { explodeFail("no_flip_button", evidence()); return; }
        const float y = at.Max.y + ImGui::GetStyle().ItemSpacing.y + frame * 0.5f;
        const float x = panel->Pos.x + pad;
        if (!drag(ImVec2(x + frame, y), ImVec2(x + panel->Size.x * 0.15f, y))) return;
        const float t = (offsets[0] * normals[0][2] - lo.z) / std::max(hi.z - lo.z, 1e-6f);
        if (!check("slider_moves_cut", t > 0.02f && t < 0.45f, evidence())) return;
        shoot("section_slider");
        next(24);
        return;
    }
    case 24: {
        ImVec2 tail, head;
        if (E.input.phase == 0 && !ui::sectionArrow(tail, head)) { explodeFail("no_arrow", evidence()); return; }
        const ImVec2 grab((tail.x + head.x) * 0.5f, (tail.y + head.y) * 0.5f);
        const ImVec2 by((head.x - tail.x) * 0.3f, (head.y - tail.y) * 0.3f);
        if (!drag(grab, ImVec2(grab.x + by.x, grab.y + by.y))) return;
        // The arrow is 0.6 of the model's radius long, so 0.3 of it is 0.18 of the radius.
        const float moved = offsets[0] - E.cutAt, want = 0.18f * r.modelRadius();
        auto seen = evidence();
        seen["moved"] = moved;
        seen["want"] = want;
        if (!check("arrow_moves_cut", moved > want * 0.6f && moved < want * 1.2f && st.yaw == 35.0f, seen)) return;
        shoot("section_arrow");
        next(25);
        return;
    }
    case 25:
        if (E.input.phase == 0 && !rectOf("Flip", at)) { explodeFail("no_flip_button", evidence()); return; }
        if (E.input.phase == 0) E.cutAt = offsets[0];
        if (!E.input.click(at.GetCenter())) return;
        if (!check("flip_keeps_position", std::fabs(offsets[0] + E.cutAt) < 1e-3f, evidence())) return;
        next(26);
        return;
    case 26: case 27:
        if (E.input.phase == 0 && !rectOf("Add a cut", at)) { explodeFail("no_add_button", evidence()); return; }
        if (!E.input.click(at.GetCenter())) return;
        if (!check(E.step == 26 ? "second_cut" : "third_cut", cuts == E.step - 24, evidence())) return;
        shoot(E.step == 26 ? "section_two_cuts" : "section_three_cuts");
        next(E.step + 1);
        return;
    case 28:
        if (!E.input.click(titleButton(1))) return;
        if (!check("fold_keeps_cuts", shown && cuts == 3 && !rectOf("Flip", at), evidence())) return;
        shoot("section_folded");
        next(29);
        return;
    case 29:
        if (!E.input.click(titleButton(0))) return;
        next(30);
        return;
    case 30:
        if (!check("end_restores_model", !shown && cuts == 0, evidence())) return;
        E.report["ok"] = true;
        E.done = true;
        return;
    }
}

bool explodeEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& E = g_explode;
    if (!E.want) return false;
    ++st.frame;
    if (E.dir.empty()) {
        const std::filesystem::path shot = screenshotPath && *screenshotPath ? screenshotPath : "";
        const char* repo = std::getenv("CHUDWARE_REPO");
        E.dir = shot.has_parent_path() ? shot.parent_path().string()
                                       : std::string(repo ? repo : ".") + "/scratch/explode_shots";
        std::error_code ec;
        std::filesystem::create_directories(E.dir, ec);
    }
    if (!E.capture.empty() && (!st.rpc.busy() || ++E.captureWait > 600)) {
        writeBackbufferPng(E.capture.c_str(), dw, dh, E.done ? screenshotPath : nullptr);
        std::printf("explode: screenshot -> %s (%dx%d)\n", E.capture.c_str(), dw, dh);
        std::fflush(stdout);
        E.report["captures"].push_back(E.capture);
        E.capture.clear();
        E.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (E.done && E.capture.empty()) {
        const std::string path = E.dir + "/explode_report.json";
        E.report["seconds"] = pipingNow() - E.started;
        std::ofstream out(path, std::ios::trunc);
        out << E.report.dump(2) << '\n';
        out.close();
        std::printf("explode: report -> %s ok=%d\n", path.c_str(), (int)E.report.value("ok", false));
        std::fflush(stdout);
        if (E.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// CHUDWARE_SHOT=featurestate: native document authority through the actual PM and tab listener.
struct FeatureStateShot {
    bool init = false, want = false, done = false, failed = false, dragApplied = false;
    int step = 0, settle = 0, refreshRevision = -1, saveResult = -1;
    double started = 0.0;
    SceneShotInput input;
    std::string dir, path, feature, capture, queued;
    std::string backgroundDoc, backgroundPath, foregroundDoc, foregroundPath, foregroundFeature;
    nlohmann::json report;
};
static FeatureStateShot g_featureState;

static bool featureStateCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_featureState;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("[featurestate-shot] %s %s %s\n", ok ? "PASS" : "FAIL", name,
                evidence.dump().c_str());
    std::fflush(stdout);
    if (!ok) {
        P.failed = P.done = true;
        P.report["failure"] = name;
        P.queued.clear();
        P.capture = P.dir + "/FAILED.png";
    }
    return ok;
}

void featureStateTick(AppState& st) {
    auto& P = g_featureState;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "featurestate") == 0;
        if (!P.want) return;
        const char* out = std::getenv("CHUDWARE_FEATURESTATE_OUT");
        P.dir = out ? out : "scratch/featurestate_shots";
        std::error_code ec;
        std::filesystem::create_directories(P.dir, ec);
        P.path = (std::filesystem::absolute(P.dir) / "qualification.step+").string();
        P.started = pipingNow();
        P.report = {{"scenario", "featurestate"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120.0) {
        featureStateCheck("timeout", false, {{"step", P.step}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || st.rpc.busy() || !P.capture.empty()) return;
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) { P.capture = std::move(P.queued); P.queued.clear(); return; }

    auto shoot = [&](const char* name) {
        P.queued = P.dir + "/" + name + ".png";
        P.settle = 4;
        ++P.step;
    };
    auto nativeState = [&]() {
        std::string error;
        const auto docs = st.docMirror.list(st.worker, error);
        for (const auto& doc : docs)
            if (doc.value("doc_id", std::string()) == st.docMirror.docId()) return doc;
        return nlohmann::json{{"error", error}};
    };
    auto stateMatches = [&](bool dirty) {
        const auto native = nativeState();
        return featureStateCheck(dirty ? "native_and_tab_dirty" : "native_and_tab_clean",
            native.contains("dirty") && native["dirty"] == dirty &&
            native.value("revision", -1) == st.docMirror.revision() &&
            st.docTabs[st.activeTab].dirty == dirty,
            {{"native", native}, {"tab_dirty", st.docTabs[st.activeTab].dirty},
             {"mirror_revision", st.docMirror.revision()}});
    };
    auto formValues = [&]() {
        nlohmann::json values = nlohmann::json::object();
        for (const auto& item : st.propertyManager->calloutItems(st)) values[item.label] = item.value;
        return values;
    };
    auto dimensions = [&]() {
        nlohmann::json values = nlohmann::json::object();
        for (const auto& feature : st.docMirror.tree()["features"]) {
            if (feature.value("id", std::string()) != P.feature) continue;
            for (const char* key : {"length", "width", "height"}) {
                const auto& value = feature["params"][key];
                values[key] = value.is_object() ? value["value"] : value;
            }
        }
        return values;
    };
    auto save = [&](int nextStep) {
        st.docTabs[st.activeTab].path = P.path;
        P.saveResult = -1;
        P.step = nextStep;
        ui::saveDocTab(st, st.activeTab, false, [&P](ui::TabSaveResult result) {
            P.saveResult = static_cast<int>(result);
        });
    };
    auto saved = [&]() {
        return featureStateCheck("ordinary_tab_save",
                                 P.saveResult == static_cast<int>(ui::TabSaveResult::Saved),
                                 {{"path", P.path}, {"result", P.saveResult}}) && stateMatches(false);
    };
    auto reopen = [&]() {
        std::string error;
        const std::string oldId = st.docMirror.docId();
        nlohmann::json closed;
        if (!featureStateCheck("close_before_cache_reopen",
                st.worker.call("doc_close", {{"doc_id", oldId}}, closed, error) &&
                !closed.contains("code"), {{"error", error}, {"response", closed}})) return false;
        st.closeDocTab(st.activeTab);
        const bool opened = st.docMirror.open(st.worker, P.path, error);
        if (!featureStateCheck("saved_cache_reopen", opened &&
                st.docMirror.lastOpenedCacheHit() && st.docMirror.lastOpenedWarm(),
                {{"error", error}, {"cache_hit", st.docMirror.lastOpenedCacheHit()},
                 {"warm", st.docMirror.lastOpenedWarm()}})) return false;
        st.addDocTab(false);
        st.docTabs[st.activeTab].path = P.path;
        if (!st.docMirror.lastOpenedAicm().empty()) {
            const bool loaded = st.loadDocMesh(st.docMirror.lastOpenedAicm(), error);
            if (!featureStateCheck("cached_mesh_load", loaded, {{"error", error}})) return false;
        }
        return stateMatches(false);
    };
    std::string err;
    switch (P.step) {
    case 0: {
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(P.dir).string();
        const bool created = st.docMirror.newPart(st.worker, err);
        if (!featureStateCheck("new_part", created, {{"error", err}})) return;
        st.addDocTab(false);
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Qualification box"},
                {"params", {{"length", 40}, {"width", 30.0}, {"height", 20}}},
                {"refs", nlohmann::json::object()}}}}}));
        P.feature = r.id_map.value("$0", std::string());
        if (!featureStateCheck("canonical_numeric_box", r.ok && !P.feature.empty(),
                               {{"response_tree", r.tree}, {"error", r.error_message}})) return;
        if (!stateMatches(true)) return;
        save(1000);
        return;
    }
    case 1000: {
        if (!saved() || !reopen()) return;
        P.refreshRevision = st.docMirror.revision();
        if (!featureStateCheck("opened_revision_zero", P.refreshRevision == 0,
                               {{"revision", P.refreshRevision}})) return;
        P.step = 0;
        shoot("01_open_clean");
        return;
    }
    case 1: {
        if (!featureStateCheck("open_actual_property_manager",
                st.propertyManager->openForEdit(st, P.feature), {{"feature", P.feature}})) return;
        const auto values = formValues();
        if (!featureStateCheck("canonical_dimensions_and_labels",
                values.size() == 3 && values.value("Length", "") == "40 mm" &&
                values.value("Width", "") == "30 mm" && values.value("Height", "") == "20 mm",
                {{"displayed", values}, {"canonical", dimensions()}})) return;
        const bool resynced = st.docMirror.resync(st.worker);
        if (!featureStateCheck("unchanged_tree_resync", resynced,
                               {{"revision", st.docMirror.revision()}}) || !stateMatches(false)) return;
        const auto snapshot = st.docMirror.snapshot();
        if (!featureStateCheck("unchanged_snapshot_restore", st.docMirror.restoreSnapshot(snapshot),
                               {{"revision", snapshot.revision}}) || !stateMatches(false)) return;
        std::string aicm;
        const bool activated = st.docMirror.activate(st.worker, snapshot.docId, aicm, err);
        if (!featureStateCheck("unchanged_activation",
                activated && st.docMirror.revision() == P.refreshRevision, {{"error", err}}) ||
            !stateMatches(false)) return;
        shoot("02_edit_40_30_20_clean");
        return;
    }
    case 2: {
        st.propertyManager->closeIfActive();
        st.settings.units = Units::IPS;
        if (!featureStateCheck("ips_edit_open", st.propertyManager->openForEdit(st, P.feature),
                               {{"feature", P.feature}})) return;
        const auto values = formValues();
        bool correct = values.size() == 3;
        for (const auto& item : {std::pair<const char*, double>{"Length", 40.0},
                                {"Width", 30.0}, {"Height", 20.0}}) {
            const auto value = values.value(item.first, std::string());
            correct = correct && value.find("in") != std::string::npos &&
                std::abs(std::strtod(value.c_str(), nullptr) - item.second / 25.4) < 0.001;
        }
        if (!featureStateCheck("canonical_mm_displayed_in_inches", correct, {{"displayed", values}}) ||
            !stateMatches(false)) return;
        st.propertyManager->closeIfActive();
        st.settings.units = Units::MMGS;
        if (!featureStateCheck("drag_form_open", st.propertyManager->openForEdit(st, P.feature),
                               {{"feature", P.feature}})) return;
        ++P.step;
        P.settle = 4;
        return;
    }
    case 3: {
        if (!P.dragApplied) {
            ImVec2 lo, hi;
            if (!ui::viewportClearRect(lo, hi)) {
                featureStateCheck("drag_viewport_available", false, {{"feature", P.feature}});
                return;
            }
            // A real viewport click releases the auto-focused dimension text editor
            // before its drag consumer runs; mutating the field under active text input
            // races ImGui's retained edit buffer rather than exercising a human gesture.
            if (!P.input.click(ImVec2(lo.x + (hi.x - lo.x) * 0.02f,
                                      lo.y + (hi.y - lo.y) * 0.12f))) return;
            if (!featureStateCheck("dimension_drag_consumer",
                    st.propertyManager->dragSetDim("length", 42.0), {{"feature", P.feature}})) return;
            P.dragApplied = true;
            P.settle = 4;
            return;
        }
        const auto dims = dimensions();
        if (!featureStateCheck("actual_pm_preview_keeps_other_dimensions",
                dims == nlohmann::json{{"length", 42.0}, {"width", 30.0}, {"height", 20.0}},
                {{"canonical", dims}, {"displayed", formValues()}}) || !stateMatches(true)) return;
        st.propertyManager->closeIfActive();
        save(3000);
        return;
    }
    case 3000: {
        if (!saved()) return;
        // The engine commits outside this mirror, just as another human/agent writer does.
        nlohmann::json response;
        const bool edited = st.worker.call("doc_apply_ops", {{"doc_id", st.docMirror.docId()},
            {"base_revision", -1}, {"origin", "system"}, {"ops", nlohmann::json::array({
                {{"op", "edit_feature"}, {"id", P.feature}, {"params", {{"height", 25.0}}}}
            })}}, response, err);
        if (!featureStateCheck("out_of_band_native_edit",
                edited && !response.contains("code"), {{"error", err}})) return;
        core::DocMirror pushed;
        std::string aicm;
        const bool adopted = pushed.adoptActivateResponse(st.docMirror.docId(), response, aicm, err) &&
                             st.docMirror.restoreSnapshot(pushed.snapshot());
        const auto foreignState = nativeState();
        if (!featureStateCheck("adopt_real_published_snapshot", adopted &&
                foreignState.value("dirty", false) && !st.docTabs[st.activeTab].dirty,
                {{"revision", response.value("revision", -1)}, {"error", err},
                 {"native", foreignState}, {"tab_dirty", st.docTabs[st.activeTab].dirty}})) return;
        if (!aicm.empty()) st.loadDocMesh(aicm, err);
        const auto human = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", P.feature}, {"params", {{"width", 35.0}}}}
        }));
        if (!featureStateCheck("arrival_order_keeps_both_edits", human.ok &&
                dimensions() == nlohmann::json{{"length", 42.0}, {"width", 35.0}, {"height", 25.0}},
                {{"canonical", dimensions()}, {"error", human.error_message}})) return;
        const auto undo = st.docMirror.undo(st.worker);
        if (!featureStateCheck("undo_keeps_foreign_edit", undo.ok &&
                dimensions() == nlohmann::json{{"length", 42.0}, {"width", 30.0}, {"height", 25.0}},
                {{"canonical", dimensions()}, {"error", undo.error_message}}) || !stateMatches(true)) return;
        const auto redo = st.docMirror.redo(st.worker);
        if (!featureStateCheck("redo_keeps_foreign_edit", redo.ok &&
                dimensions() == nlohmann::json{{"length", 42.0}, {"width", 35.0}, {"height", 25.0}},
                {{"canonical", dimensions()}, {"error", redo.error_message}}) || !stateMatches(true)) return;
        save(3001);
        return;
    }
    case 3001: {
        if (!saved() || !reopen()) return;
        const bool opened = st.propertyManager->openForEdit(st, P.feature);
        const auto displayed = formValues();
        if (!featureStateCheck("wrapped_dimensions_reopen", opened &&
                displayed == nlohmann::json{{"Length", "42 mm"}, {"Width", "35 mm"}, {"Height", "25 mm"}},
                {{"displayed", displayed}, {"canonical", dimensions()}})) return;
        P.step = 3;
        shoot("03_shared_edits_saved_clean");
        return;
    }
    case 4: {
        st.propertyManager->closeIfActive();
        const auto edit = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", P.feature},
             {"params", {{"length", {{"value", 46.0}, {"expr", "46"}}},
                         {"height", {{"value", 26.0}, {"expr", nullptr}}}}}}
        }));
        const bool opened = edit.ok && st.propertyManager->openForEdit(st, P.feature);
        const auto displayed = formValues();
        if (!featureStateCheck("expression_and_wrapped_dimensions_preserved", opened &&
                displayed == nlohmann::json{{"Length", "=46"}, {"Width", "35 mm"}, {"Height", "26 mm"}},
                {{"displayed", displayed}, {"canonical", dimensions()}, {"error", edit.error_message}}) ||
            !stateMatches(true)) return;
        shoot("04_expression_preserved");
        return;
    }
    case 5: {
        st.propertyManager->closeIfActive();
        auto makeBox = [&](int length, std::string& id, std::string& feature) {
            if (!st.docMirror.newPart(st.worker, err)) return false;
            st.clearViewportForNewDoc();
            st.addDocTab(false);
            const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
                {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Save fixture"},
                    {"params", {{"length", length}, {"width", 10}, {"height", 10}}},
                    {"refs", nlohmann::json::object()}}}}
            }));
            id = st.docMirror.docId();
            feature = result.id_map.value("$0", std::string());
            return result.ok && !id.empty() && !feature.empty();
        };
        std::string backgroundFeature;
        if (!featureStateCheck("cold_save_background_fixture",
                makeBox(12, P.backgroundDoc, backgroundFeature), {{"error", err}})) return;
        const int background = st.activeTab;
        P.backgroundPath = (std::filesystem::absolute(P.dir) / "cold_background.step+").string();
        st.docTabs[background].path = P.backgroundPath;
        if (!featureStateCheck("cold_save_foreground_fixture",
                makeBox(28, P.foregroundDoc, P.foregroundFeature), {{"error", err}})) return;
        P.foregroundPath = (std::filesystem::absolute(P.dir) / "cold_foreground.step+").string();
        st.docTabs[st.activeTab].path = P.foregroundPath;
        st.ensureTabSession(st.docTabs[background]);
        st.docTabs[background].session->cachedMirror = {};
        st.docTabs[background].session->cachedRevision = -1;
        st.docTabs[background].session->cachedDocMesh.reset();
        st.docTabs[background].meshCacheInvalidated = true;
        st.requestSaveAll = true;
        P.step = 50;
        return;
    }
    case 50: {
        if (st.requestSaveAll || st.rpc.busy()) return;
        auto savedLength = [&](const std::string& path) {
            nlohmann::json opened, closed;
            std::string error;
            if (!st.worker.call("doc_open", {{"path", path}, {"detach_path", true}}, opened, error) ||
                opened.contains("code")) return -1.0;
            double length = -1.0;
            const auto tree = opened.value("tree", nlohmann::json::object());
            for (const auto& feature : tree.value("features", nlohmann::json::array())) {
                if (feature.value("type", std::string()) != "box") continue;
                const auto value = feature.value("params", nlohmann::json::object()).value("length", nlohmann::json());
                if (value.is_number()) length = value.get<double>();
                else if (value.is_object()) length = value.value("value", -1.0);
            }
            const std::string id = opened.value("doc_id", std::string());
            if (!id.empty()) st.worker.call("doc_close", {{"doc_id", id}}, closed, error);
            return length;
        };
        const double backgroundLength = savedLength(P.backgroundPath);
        const double foregroundLength = savedLength(P.foregroundPath);
        if (!featureStateCheck("save_all_cold_background_identity",
                st.docMirror.docId() == P.foregroundDoc && st.activeTab >= 0 &&
                st.docTabs[st.activeTab].docId == P.foregroundDoc &&
                backgroundLength == 12.0 && foregroundLength == 28.0,
                {{"background_length", backgroundLength}, {"foreground_length", foregroundLength},
                 {"active_doc", st.docMirror.docId()}})) return;
        const auto edit = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", P.foregroundFeature}, {"params", {{"length", 33}}}}
        }));
        if (!featureStateCheck("save_as_failure_fixture", edit.ok && st.docTabs[st.activeTab].dirty,
                               {{"error", edit.error_message}})) return;
        P.saveResult = -1;
        P.step = 51;
        ui::saveCadDocument(st, P.foregroundDoc, P.backgroundPath, false,
            [&P](ui::TabSaveResult result) { P.saveResult = static_cast<int>(result); });
        return;
    }
    case 51: {
        if (P.saveResult < 0) return;
        const bool selected = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size();
        const std::string selectedPath = selected ? st.docTabs[st.activeTab].path : std::string();
        if (!featureStateCheck("save_as_failure_preserves_dirty_and_path",
                P.saveResult == static_cast<int>(ui::TabSaveResult::Failed) &&
                selected && st.docTabs[st.activeTab].docId == P.foregroundDoc &&
                st.docTabs[st.activeTab].dirty && selectedPath == P.foregroundPath,
                {{"result", P.saveResult}, {"path", selectedPath}})) return;
        if (std::getenv("CHUDWARE_NO_FILE_DIALOGS")) {
            int cancelled = -1;
            ui::saveDocTab(st, st.activeTab, true, [&cancelled](ui::TabSaveResult result) {
                cancelled = static_cast<int>(result);
            });
            if (!featureStateCheck("save_as_cancel_preserves_dirty_and_path",
                    cancelled == static_cast<int>(ui::TabSaveResult::Cancelled) &&
                    st.docTabs[st.activeTab].dirty && st.docTabs[st.activeTab].path == P.foregroundPath,
                    {{"result", cancelled}, {"path", st.docTabs[st.activeTab].path}})) return;
        }
        P.report["ok"] = true;
        P.done = true;
        P.capture = P.dir + "/05_save_identity.png";
        return;
    }
    }
}

bool featureStateEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& P = g_featureState;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    done = P.done;
    if (done) {
        std::ofstream out(P.dir + "/report.json", std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        if (!out || P.failed) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

// Real OpenSCAD renderer + editor actions; this scenario never supplies synthetic geometry.
struct ScadEditShot {
    bool init = false, want = false, done = false, failed = false, expectUnavailable = false;
    int step = 0, textPhase = 0, revision = -1, settle = 0, sourceTab = -1, otherTab = -1;
    int saveResult = -1;
    double started = 0;
    SceneShotInput input;
    std::string dir, path, doc, feature, otherDoc, otherFeature, datum, capture, openPath;
    nlohmann::json report, beforeBox, nativeFeatures, otherDatums, openDocs;
    std::size_t openTabCount = 0;
    uint64_t openGeneration = 0;
    std::unordered_map<uint32_t, std::array<float, 6>> otherBounds;
};
static ScadEditShot g_scadEdit;

static bool scadEditCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& s = g_scadEdit;
    s.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) {
        s.failed = s.done = true;
        s.report["failure"] = {{"name", name}, {"step", s.step},
                               {"items", ui::audit::observedItems()},
                               {"navigation", shotNavigationEvidence()}};
        s.capture = s.dir + "/FAILED.png";
    }
    return ok;
}

void scadEditTick(AppState& st) {
    auto& s = g_scadEdit;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "scad_edit") == 0;
        if (!s.want) return;
        const char* out = std::getenv("CHUDWARE_SCAD_EDIT_OUT");
        s.dir = out ? out : "scratch/scad_edit";
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        s.path = (std::filesystem::absolute(s.dir) / "source.step+").string();
        const char* missing = std::getenv("CHUDWARE_SCAD_EXPECT_UNAVAILABLE");
        s.expectUnavailable = missing && std::strcmp(missing, "1") == 0;
        s.started = pipingNow();
        s.report = {{"scenario", "scad_edit"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
        if (ec) { scadEditCheck("output_directory", false, {{"error", ec.message()}}); return; }
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    if (pipingNow() - s.started > 300) {
        scadEditCheck("timeout", false, {{"step", s.step}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    auto advance = [&](int step) { s.step = step; s.settle = 8; };
    auto click = [&](const char* label) {
        if (s.input.phase) return s.input.click(s.input.point);
        const auto* item = shotItem(label, true, "SCAD Editor");
        if (!item) { shotScrollTo(label, "SCAD Editor", true); return false; }
        return s.input.click(shotPoint(*item));
    };
    auto scoped = [&](const char* outer, const char* field, const char* primitive) -> const nlohmann::json* {
        const auto* w = ImGui::FindWindowByName("SCAD Editor");
        if (!w) return nullptr;
        ImGuiID id = w->ID;
        if (outer) id = ImHashStr(outer, 0, id);
        id = ImHashStr(field, 0, id);
        id = ImHashStr(primitive, 0, id);
        for (const auto& item : ui::audit::observedItems())
            if (item.value("id", ImGuiID(0)) == id &&
                item.value("window", std::string()) == "SCAD Editor" &&
                item.value("enabled", true)) return &item;
        return nullptr;
    };
    auto clickScoped = [&](const char* outer, const char* field, const char* primitive) {
        if (s.input.phase) return s.input.click(s.input.point);
        const auto* item = scoped(outer, field, primitive);
        if (!item || !item->value("visible", false)) {
            const char* seek = outer ? outer : "mm per source unit";
            shotScrollTo(item ? primitive : seek, "SCAD Editor", true, item); return false;
        }
        return s.input.click(shotPoint(*item));
    };
    auto clickAny = [&](const char* label) {
        if (s.input.phase) return s.input.click(s.input.point);
        const auto* item = shotItem(label);
        return item && s.input.click(shotPoint(*item));
    };
    auto number = [&](const char* outer, const char* field, const char* text) {
        auto& io = ImGui::GetIO();
        if (s.textPhase == 0) {
            if (!clickScoped(outer, field, "##v")) return false;
            s.textPhase = 1; return false;
        }
        if (s.textPhase == 1) { io.AddKeyEvent(ImGuiMod_Ctrl, true); io.AddKeyEvent(ImGuiKey_A, true); }
        if (s.textPhase == 2) { io.AddKeyEvent(ImGuiKey_A, false); io.AddKeyEvent(ImGuiMod_Ctrl, false); }
        if (s.textPhase == 3) io.AddInputCharactersUTF8(text);
        if (s.textPhase == 4) io.AddKeyEvent(ImGuiKey_Enter, true);
        if (s.textPhase == 5) io.AddKeyEvent(ImGuiKey_Enter, false);
        if (++s.textPhase < 7) return false;
        s.textPhase = 0; return true;
    };
    auto type = [&](const char* label, const char* text) {
        ImGuiIO& io = ImGui::GetIO();
        if (s.textPhase == 0) {
            if (!click(label)) return false;
            s.textPhase = 1; return false;
        }
        if (s.textPhase == 1) { io.AddKeyEvent(ImGuiMod_Ctrl, true); io.AddKeyEvent(ImGuiKey_A, true); }
        if (s.textPhase == 2) { io.AddKeyEvent(ImGuiKey_A, false); io.AddKeyEvent(ImGuiMod_Ctrl, false); }
        if (s.textPhase == 3) io.AddInputCharactersUTF8(text);
        if (++s.textPhase < 5) return false;
        s.textPhase = 0; return true;
    };
    auto params = [&]() -> nlohmann::json {
        const auto& tree = st.docMirror.tree();
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& f : tree["features"])
                if (f.value("id", std::string()) == s.feature) return f.value("params", nlohmann::json::object());
        return nlohmann::json::object();
    };
    auto bbox = [&](const std::string& doc) {
        nlohmann::json r; std::string error;
        if (!st.worker.call("doc_bbox", {{"doc_id", doc}}, r, error, 60000))
            return nlohmann::json{{"error", error}};
        return r;
    };
    auto boxIs = [](const nlohmann::json& b, double xmin, double xmax, double ymax, double zmax) {
        if (!b.contains("min") || !b.contains("max") || !b["min"].is_array() ||
            !b["max"].is_array() || b["min"].size() != 3 || b["max"].size() != 3) return false;
        return std::fabs(b["min"][0].get<double>() - xmin) < 0.05 &&
               std::fabs(b["max"][0].get<double>() - xmax) < 0.05 &&
               std::fabs(b["max"][1].get<double>() - ymax) < 0.05 &&
               std::fabs(b["max"][2].get<double>() - zmax) < 0.05;
    };
    const char* original = "size=10;\ninclude <shape.scad>\ndifference() { union() { for(i=[0:1]) translate([0,i*10,0]) plate(size); } translate([2,2,-1]) cube([2,2,6]); }\n";
    const char* changed = "size=10;\ninclude <shape.scad>\ntranslate([2,0,0]) difference() { union() { for(i=[0:1]) translate([0,i*10,0]) plate(size); } translate([2,2,-1]) cube([2,2,6]); }\n";
    // Real renderer work with many boolean cuts keeps the operation in flight across the tab switch.
    const char* slow = "size=10;\ninclude <shape.scad>\ndifference() { union() { for(i=[0:1]) translate([0,i*10,0]) plate(size); } for(i=[0:31]) translate([1+i*0.35,2,-1]) cylinder(r=0.1,h=6,$fn=24); }\n";
    std::string err;
    switch (s.step) {
    case 0: {
        if (st.rpc.busy()) return;
        nlohmann::json capability;
        const bool capOk = st.worker.call("scad_status", nlohmann::json::object(), capability, err, 60000);
        s.report["renderer_capability"] = capOk ? capability : nlohmann::json{{"error", err}};
        if (!scadEditCheck("capability_query", capOk, s.report["renderer_capability"])) return;
        if (s.expectUnavailable) {
            if (!scadEditCheck("renderer_really_missing", !capability.value("renderer_available", true) &&
                               !capability.value("available", true) &&
                               !capability.value("error", std::string()).empty(), capability)) return;
            if (!scadEditCheck("missing_renderer_baseline_part", st.docMirror.newPart(st.worker, err),
                               {{"error", err}})) return;
            st.clearViewportForNewDoc(); st.addDocTab(false);
            s.otherDoc = st.docMirror.docId(); s.otherTab = st.activeTab;
            const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
                {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Selected box"},
                    {"params", {{"length", 12.0}, {"width", 9.0}, {"height", 6.0}, {"centered", true}}}}}}}));
            s.otherFeature = r.id_map.value("$0", std::string());
            if (!scadEditCheck("missing_renderer_baseline_box", r.ok && !s.otherFeature.empty() &&
                               !r.aicm_path.empty(), {{"error", r.error_message}})) return;
            st.loadDocMeshAsync(r.aicm_path, false, true, true);
            advance(181); return;
        }
        if (!scadEditCheck("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false); s.doc = st.docMirror.docId(); s.sourceTab = st.activeTab;
        ui::openNewScadEditor(st);
        advance(90); return;
    }
    case 90: {
        if (st.rpc.busy()) return;
        if (!scadEditCheck("new_editor_visible", shotItem("##scad_source", false, "SCAD Editor") != nullptr,
                           {{"items", ui::audit::observedItems()}})) return;
        s.capture = s.dir + "/00_new_editor.png"; advance(91); return;
    }
    case 91: {
        if (st.rpc.busy()) return;
        nlohmann::json p = {{"source", original}, {"files", nlohmann::json::array({
            {{"path", "shape.scad"}, {"data_b64", "bW9kdWxlIHBsYXRlKHcpIHsgbGluZWFyX2V4dHJ1ZGUoaGVpZ2h0PTQpIHNxdWFyZShbdywgMTBdKTsgfQo="}}})},
            {"parameters", nlohmann::json::object()},
            {"parameter_schema", nlohmann::json::array({{{"name", "size"}, {"kind", "length"}}})},
            {"mm_per_source_unit", 2.0}};
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "scad"}, {"name", "SCAD fixture"},
                {"params", p}, {"refs", nlohmann::json::object()}}}}}));
        s.feature = r.id_map.value("$0", std::string());
        const auto b = bbox(s.doc);
        if (!scadEditCheck("real_renderer_fixture", r.ok && !s.feature.empty() &&
                !r.aicm_path.empty() && r.revision > 0 && boxIs(b, 0, 20, 40, 8),
                {{"status", r.feature_status}, {"error", r.error_message}, {"bbox", b}})) return;
        st.loadDocMeshAsync(r.aicm_path, false, true, true);
        st.selectedFeatureId = s.feature;
        ui::openScadEditor(st, s.doc, s.feature);
        advance(100); return;
    }
    case 100:
        if (st.rpc.busy()) return;
        s.capture = s.dir + "/01_source.png"; advance(109); return;
    case 109:
        if (click("OpenSCAD status")) advance(110);
        return;
    case 110:
        if (click("Recheck")) advance(101);
        return;
    case 101:
        if (clickScoped(nullptr, "source_unit", "##combo")) advance(102);
        return;
    case 102:
        if (clickAny("cm")) advance(103);
        return;
    case 103:
        if (st.rpc.busy()) return;
        if (number(nullptr, "source_factor", "2")) advance(104);
        return;
    case 104:
        if (st.rpc.busy()) return;
        if (click("Refresh parameter controls")) advance(105);
        return;
    case 105:
        if (st.rpc.busy()) return;
        if (shotItem("Number", false, "SCAD Editor")) {
            if (click("Number")) advance(107);
        } else if (clickScoped("size", "kind", "##combo")) advance(106);
        return;
    case 106:
        if (clickAny("Number")) advance(107);
        return;
    case 107:
        if (st.rpc.busy()) return;
        if (shotItem("Length (mm)", false, "SCAD Editor")) {
            if (click("Length (mm)")) advance(1);
        } else if (clickScoped("size", "kind", "##combo")) advance(108);
        return;
    case 108:
        if (clickAny("Length (mm)")) advance(1);
        return;
    case 1:
        if (st.rpc.busy()) return;
        if (type("##scad_source", changed)) advance(2);
        return;
    case 2:
        if (click("Apply / Rebuild")) advance(3);
        return;
    case 3: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto b = bbox(s.doc);
        if (!scadEditCheck("source_edit_same_feature", params().value("source", std::string()) == changed &&
                st.selectedFeatureId == s.feature && boxIs(b, 4, 24, 40, 8),
                {{"params", params()}, {"feature", st.selectedFeatureId}, {"bbox", b}})) return;
        s.capture = s.dir + "/02_source_applied.png"; advance(4); return;
    }
    case 4: {
        // Resolve the exact size/value/##v ID, not the last numeric field on screen.
        if (number("size", "value", "30")) advance(5);
        return;
    }
    case 5:
        if (click("Apply / Rebuild")) advance(6);
        return;
    case 6: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto b = bbox(s.doc);
        if (!scadEditCheck("typed_length_same_feature",
                params().value("parameters", nlohmann::json::object()).value("size", 0.0) == 30.0 &&
                st.selectedFeatureId == s.feature && boxIs(b, 4, 34, 40, 8),
                {{"params", params()}, {"feature", st.selectedFeatureId}, {"bbox", b}})) return;
        s.revision = st.docMirror.revision(); s.beforeBox = b;
        s.capture = s.dir + "/03_parameter_applied.png"; advance(7); return;
    }
    case 7:
        if (type("##scad_source", "this is invalid SCAD {{{")) advance(8);
        return;
    case 8:
        if (click("Apply / Rebuild")) advance(9);
        return;
    case 9: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const nlohmann::json* diagnostic = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("window", std::string()) == "SCAD Editor" &&
                item.value("text_only", false) &&
                item.value("label", std::string()).find("Rebuild rejected") != std::string::npos) {
                diagnostic = &item; break;
            }
        // Observations are from the previous rendered frame; the async completion can
        // arrive after that frame. Wait for the actual rejection, bounded by scenario timeout.
        if (!diagnostic) return;
        if (diagnostic && (!diagnostic->value("visible", false) ||
            (*diagnostic)["full_rect"][1].get<float>() < (*diagnostic)["clip"][1].get<float>() ||
            (*diagnostic)["full_rect"][1].get<float>() + ImGui::GetTextLineHeight() >
                (*diagnostic)["clip"][3].get<float>())) {
            shotScrollTo("Diagnostics", "SCAD Editor", false, diagnostic); return;
        }
        const auto b = bbox(s.doc);
        if (!scadEditCheck("invalid_source_preserves_model", st.docMirror.revision() == s.revision &&
                params().value("source", std::string()) == changed && b == s.beforeBox && diagnostic,
                {{"revision", st.docMirror.revision()}, {"params", params()}, {"bbox", b},
                 {"rendered_items", ui::audit::observedItems()}})) return;
        s.capture = s.dir + "/04_diagnostics.png"; advance(10); return;
    }
    case 10:
        if (click("Revert draft")) advance(11);
        return;
    case 11: {
        if (st.rpc.busy()) return;
        st.docTabs[st.activeTab].path = s.path;
        s.saveResult = -1;
        s.step = 111;
        ui::saveDocTab(st, st.activeTab, false, [&s](ui::TabSaveResult result) {
            s.saveResult = static_cast<int>(result);
        });
        return;
    }
    case 111: {
        if (st.rpc.busy() || s.saveResult < 0) return;
        if (!scadEditCheck("save_native", s.saveResult == static_cast<int>(ui::TabSaveResult::Saved),
                           {{"path", s.path}, {"result", s.saveResult}})) return;
        if (!scadEditCheck("reopen_native", st.docMirror.open(st.worker, s.path, err),
                           {{"error", err}})) return;
        st.addDocTab(false); s.doc = st.docMirror.docId(); s.sourceTab = st.activeTab;
        const auto b = bbox(s.doc);
        if (!scadEditCheck("source_and_scale_restored",
                params().value("source", std::string()) == changed &&
                params().value("mm_per_source_unit", 0.0) == 2.0 &&
                params().value("parameters", nlohmann::json::object()).value("size", 0.0) == 30.0 &&
                params().value("files", nlohmann::json::array()).size() == 1 &&
                st.docMirror.lastOpenedCacheHit() && st.docMirror.lastOpenedWarm() && boxIs(b, 4, 34, 40, 8),
                {{"params", params()}, {"cache_hit", st.docMirror.lastOpenedCacheHit()},
                 {"warm", st.docMirror.lastOpenedWarm()}, {"bbox", b}})) return;
        s.revision = st.docMirror.revision();
        ui::openScadEditor(st, s.doc, s.feature);
        s.capture = s.dir + "/05_reopened.png"; advance(12); return;
    }
    case 12:
        if (st.rpc.busy()) return;
        if (click("Convert managed code to native")) advance(13);
        return;
    case 13: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const nlohmann::json* rejection = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("window", std::string()) == "SCAD Editor" &&
                item.value("text_only", false) &&
                item.value("label", std::string()).find("managed native graph cannot be restored") != std::string::npos) {
                rejection = &item; break;
            }
        // The RPC callback precedes the next rendered observation.
        if (!rejection) return;
        if (!rejection->value("visible", false)) {
            shotScrollTo("Diagnostic", "SCAD Editor", false, rejection); return;
        }
        const auto b = bbox(s.doc);
        if (!scadEditCheck("unmanaged_conversion_rejected",
                st.docMirror.revision() == s.revision &&
                params().value("source", std::string()) == changed && boxIs(b, 4, 34, 40, 8),
                {{"params", params()}, {"bbox", b}, {"diagnostic", *rejection}})) return;
        s.capture = s.dir + "/05b_unmanaged_conversion_rejected.png"; advance(14); return;
    }
    case 14: {
        if (st.rpc.busy()) return;
        if (!scadEditCheck("other_new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false); s.otherDoc = st.docMirror.docId(); s.otherTab = st.activeTab;
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Selected box"},
                {"params", {{"length", {{"value", 12.0}, {"expr", nullptr}}},
                            {"width", {{"value", 9.0}, {"expr", nullptr}}},
                            {"height", {{"value", 6.0}, {"expr", nullptr}}}, {"centered", true}}}}}}}));
        s.otherFeature = r.id_map.value("$0", std::string());
        if (!scadEditCheck("other_box", r.ok && !s.otherFeature.empty() && !r.aicm_path.empty(),
                           {{"status", r.feature_status}, {"error", r.error_message}})) return;
        s.nativeFeatures = st.docMirror.tree().value("features", nlohmann::json::array());
        st.loadDocMeshAsync(r.aicm_path, false, true, true);
        st.selectedFeatureId = s.otherFeature;
        ui::openScadConversion(st);
        advance(15); return;
    }
    case 15:
        if (st.rpc.busy()) return;
        if (click("Convert native to code")) advance(16);
        return;
    case 16: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto tree = st.docMirror.tree();
        std::string projected;
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& f : tree["features"])
                if (f.value("type", std::string()) == "scad") projected = f.value("id", std::string());
        if (!scadEditCheck("native_to_managed_code", !projected.empty(),
                           {{"tree", tree}, {"bbox", bbox(s.otherDoc)}})) return;
        ui::openScadEditor(st, s.otherDoc, projected);
        s.capture = s.dir + "/06_managed_projection.png"; advance(17); return;
    }
    case 17:
        if (st.rpc.busy()) return;
        if (click("Convert managed code to native")) advance(18);
        return;
    case 18: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto tree = st.docMirror.tree();
        bool restored = false;
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& f : tree["features"])
                if (f.value("id", std::string()) == s.otherFeature && f.value("type", std::string()) == "box")
                    restored = true;
        if (!scadEditCheck("managed_code_to_native", restored &&
                           tree.value("features", nlohmann::json::array()) == s.nativeFeatures,
                           {{"tree", tree}, {"bbox", bbox(s.otherDoc)}})) return;
        advance(181); return;
    }
    case 181: {
        if (st.rpc.busy()) return;
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "plane"}, {"name", "Selected datum"},
                {"params", {{"method", "offset"}, {"offset", 17.0}}},
                {"refs", {{"base", "plane.top"}}}}}}}));
        s.datum = r.id_map.value("$0", std::string());
        const auto datums = st.docMirror.refDatums();
        bool found = false;
        if (datums.is_array()) for (const auto& d : datums)
            if (d.is_object() && d.value("id", std::string()) == s.datum) found = true;
        if (!scadEditCheck("selected_datum_created", r.ok && !s.datum.empty() && found,
                           {{"status", r.feature_status}, {"error", r.error_message}, {"datums", datums}})) return;
        if (!r.aicm_path.empty()) st.loadDocMeshAsync(r.aicm_path, false, true, true);
        st.selectedFeatureId = s.datum;
        advance(180); return;
    }
    case 180:
        if (!st.hasDocMesh || st.bodyBBoxCache.empty()) return;
        s.otherBounds = st.bodyBBoxCache;
        s.otherDatums = st.docMirror.refDatums();
        if (s.expectUnavailable) { advance(23); return; }
        st.switchToTab(s.sourceTab); advance(19); return;
    case 19:
        if (st.rpc.busy()) return;
        ui::openScadEditor(st, s.doc, s.feature);
        advance(20); return;
    case 20:
        if (st.rpc.busy()) return;
        if (type("##scad_source", slow)) advance(21);
        return;
    case 21:
        if (s.input.phase == 3 && st.rebuildsInFlight > 0) {
            // Switch after the real button release, while the mutation is still in flight.
            s.input.phase = 0;
            st.switchToTab(s.otherTab); advance(22); return;
        }
        click("Apply / Rebuild");
        return;
    case 22: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto b = bbox(s.doc);
        if (!scadEditCheck("background_completion_keeps_selection",
                st.docMirror.docId() == s.otherDoc && st.activeTab == s.otherTab &&
                st.selectedFeatureId == s.datum && st.hasDocMesh &&
                st.docMirror.refDatums() == s.otherDatums &&
                st.bodyBBoxCache == s.otherBounds && boxIs(b, 0, 30, 40, 8),
                {{"active_doc", st.docMirror.docId()}, {"expected_doc", s.otherDoc},
                 {"selected_feature", st.selectedFeatureId}, {"expected_feature", s.datum},
                 {"datums", st.docMirror.refDatums()}, {"expected_datums", s.otherDatums},
                 {"visible_mesh_unchanged", st.bodyBBoxCache == s.otherBounds}, {"background_bbox", b}})) return;
        s.capture = s.dir + "/07_background_selection.png"; advance(23); return;
    }
    case 23: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto docs = st.docMirror.list(st.worker, err);
        if (!scadEditCheck("snapshot_before_failed_open", err.empty() && docs.is_array() &&
                           st.docMirror.docId() == s.otherDoc && st.selectedFeatureId == s.datum &&
                           st.docMirror.refDatums() == s.otherDatums,
                           {{"error", err}, {"doc", st.docMirror.docId()}})) return;
        std::set<std::string> ids;
        for (const auto& d : docs) if (d.is_object()) ids.insert(d.value("doc_id", std::string()));
        s.openDocs = ids;
        s.openTabCount = st.docTabs.size();
        s.openGeneration = st.docMirror.mutationGen();
        const char* name = s.expectUnavailable ? "missing_renderer.scad" : "invalid_source.scad";
        s.openPath = (std::filesystem::absolute(s.dir) / name).string();
        std::ofstream fixture(s.openPath, std::ios::binary | std::ios::trunc);
        fixture << (s.expectUnavailable ? "cube([10, 10, 10]);\n" : "this is invalid SCAD {{{\n");
        fixture.close();
        if (!scadEditCheck("write_failed_open_fixture", bool(fixture), {{"path", s.openPath}})) return;
        if (!scadEditCheck("failed_open_started", ui::featureTreeOpenPath(st, s.openPath),
                           {{"path", s.openPath}})) return;
        advance(24); return;
    }
    case 24: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        std::string failure;
        const std::string name = std::filesystem::path(s.openPath).filename().string();
        {
            std::lock_guard<std::mutex> lock(st.logMtx);
            for (const auto& line : st.log)
                if (line.find("[err] open: Open failed: " + name) != std::string::npos) failure = line;
        }
        if (failure.empty()) return;
        const auto docs = st.docMirror.list(st.worker, err);
        std::set<std::string> ids;
        for (const auto& d : docs) if (d.is_object()) ids.insert(d.value("doc_id", std::string()));
        if (!scadEditCheck(s.expectUnavailable ? "missing_renderer_open_is_atomic" : "invalid_scad_open_is_atomic",
                           err.empty() && (!s.expectUnavailable || failure.find("OpenSCAD") != std::string::npos) &&
                           nlohmann::json(ids) == s.openDocs &&
                           st.docTabs.size() == s.openTabCount && st.activeTab == s.otherTab &&
                           st.docMirror.docId() == s.otherDoc && st.selectedFeatureId == s.datum &&
                           st.docMirror.mutationGen() == s.openGeneration &&
                           st.docMirror.refDatums() == s.otherDatums && st.hasDocMesh &&
                           st.bodyBBoxCache == s.otherBounds,
                           {{"error", failure}, {"list_error", err}, {"docs_before", s.openDocs},
                            {"docs_after", ids}, {"tabs_before", s.openTabCount},
                            {"tabs_after", st.docTabs.size()}, {"active_doc", st.docMirror.docId()},
                            {"generation_before", s.openGeneration}, {"generation_after", st.docMirror.mutationGen()},
                            {"selected_feature", st.selectedFeatureId}, {"datums", st.docMirror.refDatums()},
                            {"visible_mesh_unchanged", st.bodyBBoxCache == s.otherBounds}})) return;
        s.capture = s.dir + "/08_failed_open.png";
        s.report["ok"] = true; s.done = true; return;
    }
    }
}

bool scadEditEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_scadEdit;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty()) {
        const bool saved = writeBackbufferPng(s.capture.c_str(), dw, dh, s.done ? screenshotPath : nullptr);
        s.report["captures"].push_back({{"path", s.capture}, {"written", saved}});
        if (!saved) {
            s.failed = s.done = true;
            s.report["ok"] = false;
            s.report["failure"] = {{"name", "screenshot_write"}, {"path", s.capture}};
        }
        s.capture.clear();
    }
    swapScenarioFrame(st.win);
    done = s.done;
    if (done) {
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << s.report.dump(2) << '\n'; out.close();
        if (s.failed || !out) {
            core::framestats::flushReport(); std::fflush(nullptr); std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

// A pre-ingested, privately generated catalog fixture; no catalog data or geometry is faked.
// The fixture must contain one box feature named "Catalog fixture block" with length 20 mm.
static struct PartsCatalogShot {
    bool init = false, want = false, done = false, failed = false, overflow = false;
    int step = 0, settle = 0;
    int saveResult = -1;
    double started = 0, stepStart = 0;
    std::string dir, query, partId, feature, doc, capture, saved;
    SceneShotInput input;
    nlohmann::json report;
} g_partsCatalog;

static void partsCatalogFail(const std::string& name, const nlohmann::json& evidence) {
    auto& p = g_partsCatalog;
    p.failed = p.done = true;
    p.report["failure"] = {{"name", name}, {"step", p.step}, {"evidence", evidence}};
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    p.capture = p.dir + "/FAILED.png";
}

static bool partsCatalogCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& p = g_partsCatalog;
    p.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) partsCatalogFail(name, evidence);
    return ok;
}

void partsCatalogTick(AppState& st) {
    auto& p = g_partsCatalog;
    if (!p.init) {
        p.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        p.want = st.shot && mode && std::strcmp(mode, "parts_catalog") == 0;
        if (!p.want) return;
        const char* dir = std::getenv("CHUDWARE_PARTS_SHOT_OUT");
        const char* query = std::getenv("CHUDWARE_PARTS_SHOT_QUERY");
        const char* id = std::getenv("CHUDWARE_PARTS_SHOT_ID");
        p.dir = dir ? dir : "";
        p.query = query ? query : "";
        p.partId = id ? id : "";
        p.report = {{"scenario", "parts_catalog"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
        p.started = p.stepStart = pipingNow();
        if (p.dir.empty() || p.query.empty() || p.partId.empty()) {
            p.dir = p.dir.empty() ? "." : p.dir;
            partsCatalogFail("fixture_environment", "Set CHUDWARE_PARTS_SHOT_OUT, CHUDWARE_PARTS_SHOT_QUERY and CHUDWARE_PARTS_SHOT_ID.");
            return;
        }
        std::error_code ec;
        std::filesystem::create_directories(p.dir, ec);
        if (ec) { partsCatalogFail("output_directory", ec.message()); return; }
        p.saved = (std::filesystem::absolute(p.dir) / "catalog-instance.step+").string();
    }
    if (!p.want || p.done) return;
    ui::audit::observedItems();
    if (pipingNow() - p.started > 300 || pipingNow() - p.stepStart > 90) {
        partsCatalogFail("timeout", {{"search_error", ui::parts::S().searchErr},
                         {"insert_note", ui::parts::S().insertNote},
                         {"items", ui::audit::observedItems()}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !p.capture.empty()) return;
    if (p.settle > 0) { --p.settle; return; }
    auto next = [&](int step, int settle = 4) {
        p.step = step; p.settle = settle; p.stepStart = pipingNow();
    };
    auto click = [&](const char* label) {
        if (p.input.phase) return p.input.click(p.input.point);
        const auto* item = shotItem(label);
        if (!item) return false;
        return p.input.click(shotPoint(*item));
    };
    auto feature = [&]() -> nlohmann::json {
        const auto tree = st.docMirror.tree();
        for (const auto& f : tree.value("features", nlohmann::json::array()))
            if (f.value("name", std::string()) == "Catalog fixture block" &&
                f.value("type", std::string()) == "box") return f;
        return nullptr;
    };
    auto length = [&](const nlohmann::json& f) -> double {
        if (!f.is_object() || !f.contains("params") || !f["params"].contains("length")) return -1;
        const auto& v = f["params"]["length"];
        if (v.is_number()) return v.get<double>();
        if (v.is_object() && v.value("value", nlohmann::json()).is_number())
            return v["value"].get<double>();
        return -1;
    };
    switch (p.step) {
    case 0:
        st.activeWorkspace = AppState::Workspace::PartsLibrary;
        // Keep the private fixture search local; it must not fan out to live vendor services.
        ui::parts::S().sourceFilter = 1;
        next(1, 12); return;
    case 1:
        if (click("##parts_q")) next(2); return;
    case 2:
        ImGui::GetIO().AddInputCharactersUTF8(p.query.c_str());
        next(3); return;
    case 3:
        if (click("Search##parts_go")) next(4, 8); return;
    case 4: {
        auto& s = ui::parts::S();
        if (s.searching || !s.searchDone) return;
        if (!s.searchErr.empty()) { partsCatalogFail("search", s.searchErr); return; }
        if (s.results.size() != 1 || s.results[0].id != p.partId) return;
        const auto& item = s.results[0];
        if (!partsCatalogCheck("real_search_row", true,
                {{"id", item.id}, {"name", item.name}, {"downloaded", item.downloaded},
                 {"downloadable", item.downloadable}, {"placeable", item.placeable}})) return;
        p.capture = p.dir + "/01_search.png";
        next(item.downloaded || item.placeable ? 7 : 5); return;
    }
    case 5:
    case 7: {
        const char* action = p.step == 5 ? "Download" : "Insert";
        if (p.input.phase) {
            if (p.input.click(p.input.point))
                next(p.overflow ? (p.step == 5 ? 50 : 70) : (p.step == 5 ? 6 : 8), 8);
            return;
        }
        const auto* target = shotItem(action);
        p.overflow = false;
        if (!target) {
            target = shotItem("\xe2\x80\xa6##rowmore");
            p.overflow = target != nullptr;
        }
        if (target) {
            p.input.click(shotPoint(*target));
        } else if (const auto* row = shotItem("##row")) {
            // The list reveals its direct or overflow actions on row hover.
            const ImVec2 point = shotPoint(*row);
            ImGui::GetIO().AddMousePosEvent(point.x, point.y);
        }
        return;
    }
    case 50:
    case 70: {
        const char* action = p.step == 50 ? "Download" : "Insert";
        if (click(action)) next(p.step == 50 ? 6 : 8, 8);
        return;
    }
    case 6: {
        auto& s = ui::parts::S();
        if (s.searching || !s.searchDone) return;
        if (s.results.size() == 1 && s.results[0].id == p.partId &&
            s.results[0].downloaded && s.results[0].placeable) {
            if (!partsCatalogCheck("gui_download_acquired", true, {{"id", p.partId}})) return;
            p.capture = p.dir + "/02_acquired.png"; next(7); return;
        }
        return;
    }
    case 8: {
        auto& s = ui::parts::S();
        if (s.insertBusy) return;
        if (s.insertError) { partsCatalogFail("gui_insert", s.insertNote); return; }
        if (st.activeWorkspace != AppState::Workspace::Model || !st.hasDocMesh) return;
        p.doc = st.docMirror.docId();
        const auto f = feature();
        p.feature = f.is_object() ? f.value("id", std::string()) : "";
        const auto rows = dwgTreeRows();
        if (!partsCatalogCheck("gui_insert_opened_editable_history",
                !p.doc.empty() && !p.feature.empty() && std::abs(length(f) - 20.0) < 1e-6 &&
                shotItem("Catalog fixture block", false) != nullptr,
                {{"document", p.doc}, {"feature", f}, {"tree_rows", rows},
                 {"has_mesh", st.hasDocMesh}, {"insert_note", s.insertNote}})) return;
        const bool activeTabMatches = st.activeTab >= 0 &&
            st.activeTab < static_cast<int>(st.docTabs.size()) &&
            st.docTabs[st.activeTab].docId == p.doc;
        const std::string initialPath = activeTabMatches ? st.docTabs[st.activeTab].path : "";
        if (!partsCatalogCheck("gui_insert_instance_unbound",
                               activeTabMatches && initialPath.empty(),
                               {{"document", p.doc}, {"active_tab_matches", activeTabMatches},
                                {"path", initialPath}})) return;
        p.capture = p.dir + "/03_placed.png"; next(9); return;
    }
    case 9: {
        const bool opened = st.propertyManager && st.propertyManager->openForEdit(st, p.feature);
        if (!partsCatalogCheck("native_feature_editor", opened, {{"feature", p.feature}})) return;
        p.capture = p.dir + "/04_editor.png"; next(10); return;
    }
    case 10: {
        ImVec2 lo, hi;
        if (!ui::viewportClearRect(lo, hi)) return;
        if (!p.input.click(ImVec2(lo.x + (hi.x - lo.x) * 0.02f,
                                  lo.y + (hi.y - lo.y) * 0.12f))) return;
        if (!partsCatalogCheck("dimension_drag_accepted",
                               st.propertyManager->dragSetDim("length", 25.0),
                               {{"feature", p.feature}})) return;
        next(101); return;
    }
    case 101: {
        const auto f = feature();
        if (std::abs(length(f) - 25.0) >= 1e-6) return;
        if (!partsCatalogCheck("native_dimension_edit", true, {{"feature", f}})) return;
        st.propertyManager->closeIfActive();
        p.capture = p.dir + "/05_edited.png"; next(11, 12); return;
    }
    case 11: {
        if (st.activeTab < 0 || st.activeTab >= static_cast<int>(st.docTabs.size())) {
            partsCatalogFail("active_tab", st.activeTab); return;
        }
        st.docTabs[st.activeTab].path = p.saved;
        p.saveResult = -1;
        p.step = 111;
        ui::saveDocTab(st, st.activeTab, false, [&p](ui::TabSaveResult result) {
            p.saveResult = static_cast<int>(result);
        });
        return;
    }
    case 111: {
        if (st.rpc.busy() || p.saveResult < 0) return;
        if (!partsCatalogCheck("save_instance", p.saveResult == static_cast<int>(ui::TabSaveResult::Saved),
                               {{"path", p.saved}, {"result", p.saveResult}})) return;
        std::string error;
        const bool opened = st.docMirror.open(st.worker, p.saved, error);
        if (!partsCatalogCheck("reopen_instance", opened && std::abs(length(feature()) - 25.0) < 1e-6,
                               {{"error", error}, {"feature", feature()}})) return;
        st.addDocTab(false);
        st.docTabs[st.activeTab].path = p.saved;
        const auto aicm = st.docMirror.lastOpenedAicm();
        if (!partsCatalogCheck("reopen_mesh", !aicm.empty() && st.loadDocMesh(aicm, error),
                               {{"error", error}, {"aicm", aicm}})) return;
        next(12, 15); return;
    }
    case 12:
        p.report["ok"] = true; p.done = true; p.capture = p.dir + "/06_reopened.png"; return;
    }
}

bool partsCatalogEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& p = g_partsCatalog;
    if (!p.want) return false;
    ++st.frame;
    if (!p.capture.empty()) {
        if (p.done && !p.failed) {
            // The top face can be nearly the same color as the studio background.
            // Probe the box center and all four side-face centers, so a visibly shaded
            // side can establish foreground without relying on a particular orbit.
            const auto pixels = sceneShotPixels(st, {
                {12.5f, 5.0f, 2.5f},
                {0.0f, 5.0f, 2.5f}, {25.0f, 5.0f, 2.5f},
                {12.5f, 0.0f, 2.5f}, {12.5f, 10.0f, 2.5f}}, true);
            if (!partsCatalogCheck("reopened_geometry_visible", st.hasDocMesh && pixels.value("ok", false),
                                   {{"pixels", pixels}, {"has_mesh", st.hasDocMesh}}))
                p.report["ok"] = false;
        }
        const bool saved = writeBackbufferPng(p.capture.c_str(), dw, dh, p.done ? screenshotPath : nullptr);
        p.report["captures"].push_back(p.capture);
        p.capture.clear();
        if (!saved) { p.failed = p.done = true; p.report["ok"] = false; }
    }
    std::ofstream out(p.dir + "/report.json", std::ios::trunc);
    out << p.report.dump(2) << '\n';
    out.close();
    swapScenarioFrame(st.win);
    done = p.done;
    if (!out || (p.done && p.failed)) {
        core::framestats::flushReport(); std::fflush(nullptr); std::_Exit(EXIT_FAILURE);
    }
    return true;
}

// Native, unsaved scratch part; all report reads and mutations come from the real panel/worker.
struct ModelHistoryShot {
    bool init = false, want = false, done = false, failed = false;
    bool captureExtension = false, captureSurface = false, finishAfterCapture = false;
    int step = 0, settle = 0, reportRevision = -1, externalRevision = -1, editRevision = -1;
    int captureRevision = -1;
    double started = 0, boxLength = 40.0, captureLength = 40.0;
    std::string dir, capture, captureDocId, docId, box, datum;
    nlohmann::json foreignTree, surfaceTree;
    SceneShotInput input;
    nlohmann::json report = {{"scenario", "model_history"}, {"ok", false},
                             {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
};
static ModelHistoryShot g_modelHistory;

static bool modelHistoryCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& s = g_modelHistory;
    s.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) {
        s.failed = s.done = true;
        s.report["failure"] = {{"name", name}, {"step", s.step}, {"evidence", evidence},
                               {"items", ui::audit::observedItems()},
                               {"navigation", shotNavigationEvidence()}};
        s.capture = s.dir + "/FAILED.png";
        ImGui::GetIO().AddMouseButtonEvent(0, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
    }
    return ok;
}

static const nlohmann::json* modelHistoryItem(const char* label, bool enabled) {
    for (const auto& item : ui::audit::observedItems()) {
        if (item.value("window", std::string()).find("###eval_model_history") == std::string::npos ||
            !item.value("visible", false) || item.value("enabled", true) != enabled ||
            !shotLabel(item, label)) continue;
        return &item;
    }
    return nullptr;
}

// The session cache is populated in the same GL-thread commit that uploads the
// active mesh and picking bounds. A current tree/report alone is not enough.
static bool modelHistoryMeshCurrent(AppState& st, const std::string& doc, int revision) {
    if (!st.renderer || !st.hasDocMesh || st.renderer->bodyCount() != 1 ||
        st.docMirror.docId() != doc || st.docMirror.revision() != revision ||
        st.activeTab < 0 || st.activeTab >= static_cast<int>(st.docTabs.size()) ||
        st.docTabs[st.activeTab].docId != doc) return false;
    const DocSession* session = st.activeSession();
    return session && session->cachedRevision == revision && session->cachedDocMesh &&
           !session->cachedAicmPath.empty() && session->cachedMirror.valid() &&
           session->cachedMirror.docId == doc && session->cachedMirror.revision == revision;
}

static nlohmann::json modelHistoryMeshEvidence(AppState& st) {
    const DocSession* session = st.activeSession();
    nlohmann::json bounds = nlohmann::json::array();
    for (const auto& entry : st.bodyBBoxCache)
        bounds.push_back({{"body", entry.first}, {"bbox", entry.second}});
    return {{"doc_id", st.docMirror.docId()}, {"revision", st.docMirror.revision()},
            {"cached_doc_id", session ? session->cachedMirror.docId : std::string()},
            {"cached_revision", session ? session->cachedRevision : -1},
            {"has_doc_mesh", st.hasDocMesh}, {"bounds", bounds}};
}

static bool modelHistoryBoundsMatch(AppState& st, double length, double width, double height) {
    if (st.bodyBBoxCache.size() != 1) return false;
    const auto& b = st.bodyBBoxCache.begin()->second;
    return std::fabs((b[3] - b[0]) - length) < 0.02 &&
           std::fabs((b[4] - b[1]) - width) < 0.02 &&
           std::fabs((b[5] - b[2]) - height) < 0.02;
}

static void modelHistoryCapture(AppState& st, const char* name, bool extension = false,
                         bool surface = false, bool finish = false) {
    auto& s = g_modelHistory;
    s.capture = s.dir + "/" + name;
    s.captureDocId = st.docMirror.docId();
    s.captureRevision = st.docMirror.revision();
    s.captureLength = s.boxLength;
    s.captureExtension = extension;
    s.captureSurface = surface;
    s.finishAfterCapture = finish;
}

// Project a grid over the actual fixture faces, excluding the panel and the
// same-row background reference if either would cover a 17px sample patch.
// Requiring the same patch in both the scene and composited backbuffer prevents
// ordinary UI chrome from masquerading as model geometry.
static nlohmann::json modelHistoryPixels(AppState& st, double length, bool surface, bool extension) {
    ui::simscene::ViewportCtx vp;
    ImVec2 lo, hi;
    const ImGuiWindow* panel = ImGui::FindWindowByName("Model History###eval_model_history");
    if (!panel || !panel->Active || !sceneShotViewport(st, vp) || !ui::viewportClearRect(lo, hi))
        return {{"ok", false}, {"reason", "missing_panel_or_viewport"}};
    const float left = panel->Pos.x, top = panel->Pos.y;
    const float right = left + panel->Size.x, bottom = top + panel->Size.y;
    std::vector<ImRect> occluders{ImRect(panel->Pos, ImVec2(right, bottom))};
    for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows) {
        if (!window->Active || window->Hidden || window->RootWindow != window || window == panel ||
            !(window->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Modal | ImGuiWindowFlags_Tooltip)))
            continue;
        occluders.emplace_back(window->Pos, ImVec2(window->Pos.x + window->Size.x,
                                                   window->Pos.y + window->Size.y));
    }
    auto clearOfPanels = [&](float x, float y) {
        for (const auto& rect : occluders)
            if (!(x + 9 < rect.Min.x || x - 9 > rect.Max.x ||
                  y + 9 < rect.Min.y || y - 9 > rect.Max.y)) return false;
        return true;
    };
    float oldLeft = std::numeric_limits<float>::max(), oldRight = -oldLeft;
    float oldTop = oldLeft, oldBottom = -oldLeft;
    if (extension) {
        // No point inside the old box's projected screen bounding rectangle can
        // prove that a foreign geometric extension reached the displayed mesh.
        for (int x : {-1, 1}) for (int y : {-1, 1}) for (int z : {-1, 1}) {
            const float p[3] = {20.0f * x, 15.0f * y, 10.0f * z};
            ImVec2 screen;
            if (!ui::simscene::worldToScreen(vp, p, screen))
                return {{"ok", false}, {"reason", "old_box_not_projectable"}};
            oldLeft = std::min(oldLeft, screen.x); oldRight = std::max(oldRight, screen.x);
            oldTop = std::min(oldTop, screen.y); oldBottom = std::max(oldBottom, screen.y);
        }
    }
    std::vector<std::array<float, 3>> points;
    auto add = [&](float x, float y, float z) {
        const std::array<float, 3> p{x, y, z};
        ImVec2 screen;
        if (!sceneShotPoint(st, p.data(), screen) ||
            !clearOfPanels(screen.x, screen.y) || !clearOfPanels(lo.x + 4, screen.y)) return;
        if (extension && !(screen.x + 9 < oldLeft || screen.x - 9 > oldRight ||
                           screen.y + 9 < oldTop || screen.y - 9 > oldBottom)) return;
        points.push_back(p);
    };
    const float halfLength = static_cast<float>(surface ? 20.0 : length / 2.0);
    for (int ix = 0; ix < 10; ++ix) {
        const float x = -halfLength + (2 * halfLength) * (ix + 0.5f) / 10;
        if (!surface) for (int iy = 0; iy < 7; ++iy) {
            const float y = -15.0f + 30.0f * (iy + 0.5f) / 7;
            add(x, y, 10.0f);
            if (!extension) add(x, y, -10.0f);
        }
        for (int iz = 0; iz < 5; ++iz) {
            const float z = (surface ? 0.0f : -10.0f) + 20.0f * (iz + 0.5f) / 5;
            if (extension && z < 2.0f) continue;
            add(x, -15.0f, z); add(x, 15.0f, z);
        }
    }
    for (int iy = 0; iy < 7; ++iy) for (int iz = 0; iz < 5; ++iz) {
        const float y = -15.0f + 30.0f * (iy + 0.5f) / 7;
        const float z = (surface ? 0.0f : -10.0f) + 20.0f * (iz + 0.5f) / 5;
        if (extension && z < 2.0f) continue;
        add(-halfLength, y, z); add(halfLength, y, z);
    }
    std::vector<size_t> composedIndices, sceneIndices;
    const auto composed = sceneShotPixels(st, points, true, &composedIndices);
    const auto scene = sceneShotPixels(st, points, false, &sceneIndices);
    nlohmann::json matchingPatch = nullptr;
    for (const auto index : composedIndices)
        if (std::find(sceneIndices.begin(), sceneIndices.end(), index) != sceneIndices.end()) {
            ImVec2 screen;
            if (ui::simscene::worldToScreen(vp, points[index].data(), screen))
                matchingPatch = {{"world", points[index]}, {"screen", {screen.x, screen.y}}};
            if (!matchingPatch.is_null()) break;
        }
    return {{"ok", composed.value("ok", false) && scene.value("ok", false) && !matchingPatch.is_null()},
            {"composited", composed}, {"scene", scene}, {"matching_patch", matchingPatch},
            {"eligible_points", points.size()}, {"panel_rect", {left, top, right, bottom}},
            {"occluder_count", occluders.size()},
            {"extension_only", extension},
            {"old_screen_bounds", extension ? nlohmann::json::array({oldLeft, oldTop, oldRight, oldBottom})
                                             : nlohmann::json(nullptr)}};
}

void modelHistoryTick(AppState& st) {
    auto& s = g_modelHistory;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "model_history") == 0;
        if (!s.want) return;
        const char* overrideDir = std::getenv("CHUDWARE_MODEL_HISTORY_OUT");
        const char* repo = std::getenv("CHUDWARE_REPO");
        s.dir = overrideDir && *overrideDir ? overrideDir :
                std::string(repo && *repo ? repo : ".") + "/scratch/model_history_shots";
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        s.started = pipingNow();
        if (ec) { modelHistoryCheck("output_directory", false, {{"error", ec.message()}}); return; }
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    if (pipingNow() - s.started > 240.0) {
        modelHistoryCheck("timeout", false, {{"step", s.step}, {"doc", st.docMirror.docId()},
                                            {"revision", st.docMirror.revision()},
                                            {"capture", s.capture}, {"mesh", modelHistoryMeshEvidence(st)}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    st.activeWorkspace = AppState::Workspace::Model;
    st.shotWorkspacePin = static_cast<int>(AppState::Workspace::Model);
    auto next = [&](int step, int settle = 3) { s.step = step; s.settle = settle; };
    auto feature = [&](const std::string& id) -> nlohmann::json {
        const auto& tree = st.docMirror.tree();
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& f : tree["features"])
                if (f.is_object() && f.value("id", std::string()) == id) return f;
        return nullptr;
    };
    auto click = [&](const std::string& label) {
        if (s.input.phase) return s.input.click(s.input.point);
        const auto* item = shotItem(label.c_str(), true, "###eval_model_history");
        if (!item) {
            shotScrollTo(label.c_str(), "###eval_model_history", true);
            return false;
        }
        s.report["last_control"] = *item;
        return s.input.click(shotPoint(*item));
    };
    auto reportReady = [&]() {
        if (!st.evaluateDialogs || st.rpc.busy() || st.rebuildsInFlight ||
            st.evaluateDialogs->analysisPending()) return false;
        if (!st.evaluateDialogs->analysisError().empty()) {
            modelHistoryCheck("report_error", false, {{"error", st.evaluateDialogs->analysisError()}});
            return false;
        }
        const auto& report = st.evaluateDialogs->analysisResult();
        return report.is_object() && report.value("doc_id", std::string()) == st.docMirror.docId() &&
               report.contains("revision") && report["revision"].is_number_integer() &&
               report["revision"].get<int>() == st.docMirror.revision();
    };
    auto key = [&](bool shift) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiMod_Shift, shift);
        if (!s.input.key(ImGuiKey_Z)) return false;
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        return true;
    };
    switch (s.step) {
    case 0: {
        if (st.rpc.busy()) return;
        std::string error;
        if (!modelHistoryCheck("new_scratch_part", st.docMirror.newPart(st.worker, error),
                               {{"error", error}})) return;
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        const auto ops = nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "History fixture block"},
                {"params", {{"length", 40.0}, {"width", 30.0}, {"height", 20.0}, {"centered", true}}}}}},
            {{"op", "add_feature"}, {"feature", {
                {"type", "plane"}, {"name", "Unused history datum"},
                {"params", {{"method", "offset"}, {"offset", 10.0}}},
                {"refs", {{"base", "plane.top"}}}}}}
        });
        const auto response = st.docMirror.applyOps(st.worker, ops);
        s.box = response.id_map.is_object() ? response.id_map.value("$0", std::string()) : std::string();
        s.datum = response.id_map.is_object() ? response.id_map.value("$1", std::string()) : std::string();
        s.docId = st.docMirror.docId();
        const bool loaded = response.ok && !response.aicm_path.empty() &&
                            st.loadDocMesh(response.aicm_path, error);
        if (!modelHistoryCheck("fixture_built", loaded && !s.box.empty() && !s.datum.empty() &&
                               modelHistoryBoundsMatch(st, 40.0, 30.0, 20.0),
                               {{"error", error}, {"response_error", response.error_message},
                                {"box", s.box}, {"datum", s.datum}, {"tree", st.docMirror.tree()},
                                {"mesh", modelHistoryMeshEvidence(st)}})) return;
        st.showRibbon = true;
        st.ribbonTab = AppState::RT_Evaluate;
        st.showFeatureTree = true;
        st.leftPaneTab = AppState::LP_FeatureManager;
        st.yaw = 35; st.pitch = 30; st.zoom = 1.0f;
        next(1, 8); return;
    }
    case 1:
    case 20: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) next(s.step == 1 ? 2 : 21);
            return;
        }
        const nlohmann::json* target = nullptr;
        for (const auto& item : ui::audit::observedItems()) {
            const auto window = item.value("window", std::string());
            if (window.find("##RibbonBody") == std::string::npos || !item.value("visible", false)) continue;
            ImGuiWindow* w = ImGui::FindWindowByName(window.c_str());
            if (!w) continue;
            const ImGuiID scope = ImHashStr("eval_model_history", 0, w->ID);
            const ImGuiID actual = item.value("id", ImGuiID(0));
            if (actual == ImHashStr("##main", 0, scope) ||
                actual == ImHashStr("##msm", 0, scope) ||
                actual == ImHashStr("##sm", 0, scope)) {
                target = &item;
                break;
            }
        }
        if (!target) return;
        s.report["ribbon_control"] = *target;
        s.input.click(shotPoint(*target));
        return;
    }
    case 2: {
        if (!reportReady()) return;
        const auto& result = st.evaluateDialogs->analysisResult();
        bool warning = false, preview = false;
        if (result.contains("findings") && result["findings"].is_array())
            for (const auto& f : result["findings"])
                if (f.is_object() && f.value("code", std::string()) == "unused_datum" &&
                    f.value("severity", std::string()) == "warning" &&
                    f.value("auto_fixable", false) &&
                    f.contains("feature_ids") && f["feature_ids"].is_array())
                    for (const auto& id : f["feature_ids"]) warning |= id == s.datum;
        if (result.contains("safe_fixes") && result["safe_fixes"].is_array())
            for (const auto& fix : result["safe_fixes"])
                if (fix.is_object() && fix.contains("feature_ids") && fix["feature_ids"].is_array())
                    for (const auto& id : fix["feature_ids"]) preview |= id == s.datum;
        const auto* simplify = modelHistoryItem("Simplify history", true);
        const std::string datumLabel = "Unused history datum (" + s.datum + ")";
        const auto* row = shotItem(datumLabel.c_str(), true, "###eval_model_history");
        if (!simplify || !row) return;
        s.reportRevision = result["revision"].get<int>();
        s.report["initial_report"] = result;
        if (!modelHistoryCheck("native_warning_and_rendered_preview",
                result.value("complete", false) && warning && preview &&
                st.evaluateDialogs->openWindowKind() == "model_history",
                {{"report", result}, {"preview_control", *row}, {"simplify_control", *simplify}})) return;
        next(3); return;
    }
    case 3: {
        const std::string label = "Unused history datum (" + s.datum + ")";
        if (!click(label)) return;
        next(4); return;
    }
    case 4:
        if (!modelHistoryCheck("finding_selects_real_tree_feature",
                               st.selectedFeatureId == s.datum && st.showFeatureTree &&
                               st.leftPaneTab == AppState::LP_FeatureManager,
                               {{"selected", st.selectedFeatureId}, {"expected", s.datum}})) return;
        modelHistoryCapture(st, "00_preview_selection.png"); next(5); return;
    case 5: {
        const char* label = "Warning - Datum may be unused";
        const auto* visible = shotItem(label, true, "###eval_model_history");
        if (!visible) { shotScrollTo(label, "###eval_model_history", true); return; }
        if (!modelHistoryCheck("warning_visibly_rendered", true, {{"item", *visible}})) return;
        modelHistoryCapture(st, "01_warning.png"); next(6); return;
    }
    case 6: {
        // Advance the native document behind the panel with a genuine shape edit.
        nlohmann::json response;
        std::string error;
        const auto op = nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", s.box}, {"params", {{"length", 70.0}}}}
        });
        const bool called = st.worker.call("doc_apply_ops",
            {{"doc_id", s.docId}, {"base_revision", s.reportRevision}, {"ops", op}},
            response, error, 60000);
        s.externalRevision = response.is_object() ? response.value("revision", -1) : -1;
        s.foreignTree = response.is_object() ? response.value("tree", nlohmann::json()) : nlohmann::json();
        if (!modelHistoryCheck("foreign_edit_advanced_native_only",
                called && response.is_object() && !response.contains("code") &&
                !response.contains("rejected_tree") && s.foreignTree.is_object() &&
                s.externalRevision > s.reportRevision && st.docMirror.revision() == s.reportRevision &&
                modelHistoryBoundsMatch(st, 40.0, 30.0, 20.0),
                {{"error", error}, {"response", response}, {"mirror_revision", st.docMirror.revision()},
                 {"old_mesh", modelHistoryMeshEvidence(st)}})) return;
        next(7); return;
    }
    case 7:
        if (click("Simplify history")) next(8, 8);
        return;
    case 8: {
        if (!reportReady()) return;
        const nlohmann::json* notice = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("window", std::string()).find("###eval_model_history") != std::string::npos &&
                item.value("label", std::string()).find("Simplify history failed (stale_revision)") == 0) {
                notice = &item; break;
            }
        if (!notice || !notice->value("visible", false)) {
            shotScrollTo("Refresh report", "###eval_model_history", true, notice);
            return;
        }
        if (st.docMirror.docId() != s.docId || st.docMirror.revision() != s.externalRevision) {
            modelHistoryCheck("stale_cleanup_no_retry", false,
                              {{"expected_revision", s.externalRevision},
                               {"mesh", modelHistoryMeshEvidence(st)}, {"tree", st.docMirror.tree()}});
            return;
        }
        if (!modelHistoryMeshCurrent(st, s.docId, s.externalRevision)) return;
        nlohmann::json nativeTree;
        std::string error;
        const bool readNative = st.worker.call("doc_tree", {{"doc_id", s.docId}}, nativeTree, error, 15000);
        const auto box = feature(s.box);
        const auto params = box.is_object() ? box.value("params", nlohmann::json::object())
                                            : nlohmann::json::object();
        if (!modelHistoryCheck("stale_cleanup_rejected_and_resynced",
                st.docMirror.revision() == s.externalRevision && !feature(s.datum).is_null() &&
                st.docMirror.featureStatusCurrent() && params.is_object() &&
                params.value("length", 0.0) == 70.0 && st.docMirror.tree() == s.foreignTree &&
                readNative && nativeTree.is_object() && !nativeTree.contains("code") &&
                nativeTree.value("revision", -1) == s.externalRevision &&
                nativeTree.value("tree", nlohmann::json()) == s.foreignTree &&
                modelHistoryBoundsMatch(st, 70.0, 30.0, 20.0),
                {{"notice", *notice}, {"error", error}, {"tree", st.docMirror.tree()},
                 {"native_tree", nativeTree}, {"mesh", modelHistoryMeshEvidence(st)},
                 {"feature_status_current", st.docMirror.featureStatusCurrent()}})) return;
        s.boxLength = 70.0;
        modelHistoryCapture(st, "02_stale_rejected.png", true); next(9); return;
    }
    case 9:
        if (click("Simplify history")) next(10, 8);
        return;
    case 10: {
        if (!reportReady()) return;
        const auto& report = st.evaluateDialogs->analysisResult();
        const auto* disabled = modelHistoryItem("Simplify history", false);
        if (!disabled) return;
        s.editRevision = st.docMirror.revision();
        if (!modelHistoryCheck("cleanup_is_one_real_edit_and_now_disabled",
                s.editRevision == s.externalRevision + 1 && feature(s.datum).is_null() &&
                report.contains("safe_fixes") && report["safe_fixes"].is_array() &&
                report["safe_fixes"].empty() && st.hasDocMesh,
                {{"tree", st.docMirror.tree()}, {"report", report}, {"disabled_control", *disabled}})) return;
        modelHistoryCapture(st, "03_cleaned.png"); next(11); return;
    }
    case 11:
        if (key(false)) next(12, 8);
        return;
    case 12: {
        if (!reportReady()) return;
        if (!modelHistoryCheck("undo_restores_cleanup",
                st.docMirror.revision() > s.editRevision && !feature(s.datum).is_null(),
                {{"tree", st.docMirror.tree()}, {"revision", st.docMirror.revision()}})) return;
        modelHistoryCapture(st, "04_cleanup_undo.png"); next(13); return;
    }
    case 13:
        if (click("Refine representation")) next(14, 8);
        return;
    case 14: {
        if (!reportReady()) return;
        nlohmann::json refined, status;
        for (const auto& f : st.docMirror.tree().value("features", nlohmann::json::array()))
            if (f.is_object() && f.value("type", std::string()) == "refine") refined = f;
        const std::string id = refined.is_object() ? refined.value("id", std::string()) : std::string();
        if (st.docMirror.featureStatus().is_array())
            for (const auto& row : st.docMirror.featureStatus())
                if (row.is_object() && row.value("id", std::string()) == id) status = row;
        const bool attempted = status.is_object() && status.contains("data") && status["data"].is_object() &&
                               status["data"].value("attempted", false);
        if (!modelHistoryCheck("refine_appends_editable_real_feature",
                !id.empty() && st.docMirror.featureStatusCurrent() && status.is_object() &&
                status.value("ok", false) && attempted && st.hasDocMesh,
                {{"feature", refined}, {"native_status", status}})) return;
        s.report["refine_feature"] = refined;
        s.report["refine_status"] = status;
        s.editRevision = st.docMirror.revision();
        modelHistoryCapture(st, "05_refined.png"); next(15); return;
    }
    case 15:
        if (key(false)) next(16, 8);
        return;
    case 16: {
        if (!reportReady()) return;
        const auto id = s.report["refine_feature"].value("id", std::string());
        if (!modelHistoryCheck("refine_undo_removes_feature",
                st.docMirror.revision() > s.editRevision && feature(id).is_null(),
                {{"tree", st.docMirror.tree()}})) return;
        s.editRevision = st.docMirror.revision();
        next(17); return;
    }
    case 17:
        if (key(true)) next(18, 8);
        return;
    case 18: {
        if (!reportReady()) return;
        const auto id = s.report["refine_feature"].value("id", std::string());
        if (!modelHistoryCheck("refine_redo_restores_feature",
                st.docMirror.revision() > s.editRevision && !feature(id).is_null(),
                {{"tree", st.docMirror.tree()}})) return;
        modelHistoryCapture(st, "06_refine_redo.png"); next(19); return;
    }
    case 19: {
        // A real surf_extrude open wall has one renderable body but no solid. This
        // distinguishes the unsupported case from a merely empty document.
        if (st.rpc.busy()) return;
        std::string error;
        if (!modelHistoryCheck("new_surface_scratch_part", st.docMirror.newPart(st.worker, error),
                               {{"error", error}})) return;
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        s.docId = st.docMirror.docId();
        const auto ops = nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "sketch"}, {"name", "Surface boundary"},
                {"params", {{"entities", nlohmann::json::array()},
                            {"constraints", nlohmann::json::array()}}},
                {"refs", {{"plane", "plane.top"}}}}}},
            {{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "line"}, {"p1", {-20, -15}}, {"p2", {20, -15}}}}},
            {{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "line"}, {"p1", {20, -15}}, {"p2", {20, 15}}}}},
            {{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "line"}, {"p1", {20, 15}}, {"p2", {-20, 15}}}}},
            {{"op", "sketch_add_entity"}, {"sketch", "$0"},
             {"entity", {{"type", "line"}, {"p1", {-20, 15}}, {"p2", {-20, -15}}}}},
            {{"op", "add_feature"}, {"feature", {
                {"type", "surf_extrude"}, {"name", "Surface-only fixture"},
                {"params", {{"end", "blind"}, {"depth", {{"value", 20.0}, {"expr", nullptr}}}}},
                {"refs", {{"profile", nlohmann::json::array({
                    {{"kind", "region"}, {"sketch", "$0"}, {"centroid", {0, 0}}, {"hint_index", 0}}
                })}}}}}}
        });
        const auto response = st.docMirror.applyOps(st.worker, ops);
        const bool loaded = response.ok && !response.aicm_path.empty() &&
                            st.loadDocMesh(response.aicm_path, error);
        bool statusesOk = response.feature_status.is_array() && !response.feature_status.empty();
        if (statusesOk) for (const auto& status : response.feature_status)
            statusesOk &= status.is_object() && status.value("ok", false);
        if (!modelHistoryCheck("real_surface_only_fixture",
                loaded && statusesOk && st.docMirror.featureStatusCurrent() &&
                st.docMirror.solidPresenceKnown() && !st.docMirror.hasSolidBody() &&
                st.docBodyIds.size() == 1 && modelHistoryBoundsMatch(st, 40.0, 30.0, 20.0),
                {{"error", error}, {"response_error", response.error_message},
                 {"statuses", response.feature_status}, {"tree", st.docMirror.tree()},
                 {"solid_known", st.docMirror.solidPresenceKnown()}, {"has_solid", st.docMirror.hasSolidBody()},
                 {"body_count", st.docBodyIds.size()}, {"mesh", modelHistoryMeshEvidence(st)}})) return;
        st.yaw = 35; st.pitch = 30; st.zoom = 1.0f;
        st.showRibbon = true; st.ribbonTab = AppState::RT_Evaluate;
        next(20, 8); return;
    }
    case 21: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) next(22, 8);
            return;
        }
        if (!reportReady() || !modelHistoryMeshCurrent(st, s.docId, st.docMirror.revision())) return;
        const auto* disabled = modelHistoryItem("Refine representation", false);
        const auto* enabled = modelHistoryItem("Refine representation", true);
        if (!disabled && !enabled) return;
        if (!modelHistoryCheck("surface_only_refine_is_disabled",
                disabled && !enabled && st.docMirror.solidPresenceKnown() &&
                !st.docMirror.hasSolidBody() && !st.docBodyIds.empty(),
                {{"disabled_control", disabled ? *disabled : nlohmann::json()},
                 {"enabled_control", enabled ? *enabled : nlohmann::json()},
                 {"report", st.evaluateDialogs->analysisResult()},
                 {"solid_known", st.docMirror.solidPresenceKnown()}, {"has_solid", st.docMirror.hasSolidBody()},
                 {"body_count", st.docBodyIds.size()}})) return;
        s.editRevision = st.docMirror.revision();
        s.surfaceTree = st.docMirror.tree();
        s.input.click(shotPoint(*disabled));  // A real pointer press on the disabled control.
        return;
    }
    case 22: {
        if (!reportReady()) return;
        nlohmann::json nativeTree;
        std::string error;
        const bool readNative = st.worker.call("doc_tree", {{"doc_id", s.docId}}, nativeTree, error, 15000);
        if (!modelHistoryCheck("disabled_surface_refine_does_not_mutate",
                st.docMirror.revision() == s.editRevision && st.docMirror.tree() == s.surfaceTree &&
                readNative && nativeTree.is_object() && !nativeTree.contains("code") &&
                nativeTree.value("revision", -1) == s.editRevision &&
                nativeTree.value("tree", nlohmann::json()) == s.surfaceTree,
                {{"error", error}, {"tree", st.docMirror.tree()}, {"native_tree", nativeTree},
                 {"revision", st.docMirror.revision()}})) return;
        modelHistoryCapture(st, "07_surface_refine_disabled.png", false, true, true);
        return;
    }
    }
}

bool modelHistoryEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_modelHistory;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty() && !s.failed) {
        if (st.docMirror.docId() != s.captureDocId || st.docMirror.revision() != s.captureRevision) {
            modelHistoryCheck("capture_document_changed", false,
                              {{"expected_doc", s.captureDocId}, {"expected_revision", s.captureRevision},
                               {"mesh", modelHistoryMeshEvidence(st)}});
        } else if (!modelHistoryMeshCurrent(st, s.captureDocId, s.captureRevision)) {
            // The last-good mesh may remain visible until the async upload lands.
            // Keep the capture pending; the scenario deadline reports a failed load.
            swapScenarioFrame(st.win);
            done = false;
            return true;
        } else {
            const auto pixels = modelHistoryPixels(st, s.captureLength, s.captureSurface, s.captureExtension);
            const bool boundsMatch = modelHistoryBoundsMatch(st, s.captureSurface ? 40.0 : s.captureLength,
                                                            30.0, 20.0);
            modelHistoryCheck("capture_current_geometry_visible", boundsMatch && pixels.value("ok", false),
                              {{"capture", s.capture}, {"mesh", modelHistoryMeshEvidence(st)},
                               {"pixels", pixels}, {"bounds_match", boundsMatch}});
        }
    }
    if (!s.capture.empty()) {
        const bool finalCapture = s.finishAfterCapture && !s.failed;
        if (!writeBackbufferPng(s.capture.c_str(), dw, dh, finalCapture ? screenshotPath : nullptr)) {
            s.failed = s.done = true;
            s.report["ok"] = false;
            s.report["capture_error"] = s.capture;
        } else {
            s.report["captures"].push_back(s.capture);
            if (finalCapture) { s.report["ok"] = true; s.done = true; }
        }
        s.capture.clear();
    }
    if (s.done) {
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << s.report.dump(2) << '\n';
        out.close();
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    swapScenarioFrame(st.win);
    done = s.done;
    return true;
}

// Real part + embedded scan, including a reopen after the source file is removed.
static struct MeshReferenceShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0.0;
    std::string dir, part, reopened, source, doc, id;
    nlohmann::json report = {{"scenario", "mesh_reference"}, {"ok", false},
                             {"checks", nlohmann::json::array()}};
} g_meshReference;

static bool meshReferenceCheck(const char* name, bool ok, const nlohmann::json& evidence = {}) {
    auto& s = g_meshReference;
    s.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) {
        s.report["failure"] = name;
        s.failed = s.done = true;
        std::fprintf(stderr, "mesh_reference: FAILED %s: %s\n", name, evidence.dump().c_str());
    }
    return ok;
}

void meshReferenceShotTick(AppState& st) {
    auto& s = g_meshReference;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "mesh_reference") == 0;
        if (!s.want) return;
        const char* out = std::getenv("CHUDWARE_MESH_REFERENCE_OUT");
        s.dir = std::filesystem::absolute(out && *out ? out : "scratch/mesh_reference_shots").string();
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        if (!meshReferenceCheck("output_directory", !ec, {{"error", ec.message()}})) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        const auto fixture = std::filesystem::absolute(
            std::filesystem::path(repo && *repo ? repo : ".") / "host/tests/fixtures/mesh_reference.ply");
        s.source = (std::filesystem::path(s.dir) / "scan.ply").string();
        std::filesystem::copy_file(fixture, s.source, std::filesystem::copy_options::overwrite_existing, ec);
        if (!meshReferenceCheck("copy_scan", !ec, {{"error", ec.message()}, {"fixture", fixture.string()}})) return;
        s.part = (std::filesystem::path(s.dir) / "base.step+").string();
        s.reopened = (std::filesystem::path(s.dir) / "reopened.step+").string();
        s.started = pipingNow();
    }
    if (!s.want || s.done) return;
    if (pipingNow() - s.started > 180.0) {
        meshReferenceCheck("timeout", false, {{"step", s.step}, {"doc", st.docMirror.docId()},
                                             {"error", ui::meshReferenceView().error}});
        return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto& view = ui::meshReferenceView();
    std::string error;
    switch (s.step) {
    case 0: {
        if (st.rpc.busy()) return;
        st.activeWorkspace = AppState::Workspace::Model;
        if (!meshReferenceCheck("new_part", st.docMirror.newPart(st.worker, error), {{"error", error}})) return;
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        const auto box = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Part"},
                {"params", {{"length", 60.0}, {"width", 40.0}, {"height", 10.0},
                            {"centered", true}}}}}}
        }));
        if (!meshReferenceCheck("build_part", box.ok && !box.aicm_path.empty(),
                                {{"error", box.error_message}})) return;
        if (!meshReferenceCheck("load_part", st.loadDocMesh(box.aicm_path, error), {{"error", error}})) return;
        nlohmann::json saved;
        const bool savedOk = st.worker.call("doc_save", {{"doc_id", st.docMirror.docId()}, {"path", s.part}},
                                             saved, error, 60000) && !saved.contains("code") &&
                             saved.value("ok", true);
        if (!meshReferenceCheck("save_part", savedOk, {{"error", error}, {"result", saved}})) return;
        st.requestOpenPath = s.part;
        st.yaw = 35; st.pitch = 28; st.zoom = 0.85f;
        ++s.step;
        return;
    }
    case 1:
        if (!st.requestOpenPath.empty() || st.rebuildsInFlight || st.rpc.busy() ||
            !st.isActiveMirrorDoc() || st.activeTab < 0 || st.docTabs[st.activeTab].path != s.part ||
            !st.hasDocMesh) return;
        s.doc = st.docMirror.docId();
        ui::mutateMeshReference(st, "doc_mesh_ref_add",
            {{"name", "Scanned enclosure"}, {"path", s.source}, {"opacity", 0.30},
             {"color", {0.18, 0.55, 0.95}}, {"approximate", true},
             {"transform", {{"mm_per_unit", 1.0},
                            {"rotation", {{1,0,0}, {0,1,0}, {0,0,1}}},
                            {"translation_mm", {0,0,0}}}}});
        ++s.step;
        return;
    case 2:
        if (!view.error.empty()) { meshReferenceCheck("load_reference", false, {{"error", view.error}}); return; }
        if (view.docId != s.doc || view.writing || view.loading || view.refs.empty()) return;
        s.id = view.refs[0].value("id", std::string());
        if (s.id.empty() || !ui::meshReferenceLoaded(s.id)) return;
        if (!meshReferenceCheck("reference_and_body", st.renderer && st.renderer->bodyCount() == 1 &&
                                st.renderer->meshReferenceCount() == 1 &&
                                view.refs[0].value("triangles", 0) == 12,
                                {{"refs", view.refs}, {"body_count", st.renderer ? st.renderer->bodyCount() : 0}}))
            return;
        ui::mutateMeshReference(st, "doc_mesh_ref_update", {{"id", s.id}, {"visible", false}});
        ++s.step;
        return;
    case 3:
        if (view.writing || view.loading || view.refs.empty() ||
            view.refs[0].value("visible", true)) return;
        ui::mutateMeshReference(st, "doc_mesh_ref_update", {{"id", s.id}, {"visible", true}});
        ++s.step;
        return;
    case 4: {
        if (view.writing || view.loading || view.refs.empty() ||
            !view.refs[0].value("visible", false)) return;
        nlohmann::json saved;
        const std::string savedPath = (std::filesystem::path(s.dir) / "with_reference.step+").string();
        const bool savedOk = st.worker.call("doc_save", {{"doc_id", s.doc}, {"path", savedPath}},
                                             saved, error, 60000) && !saved.contains("code") &&
                             saved.value("ok", true);
        if (!meshReferenceCheck("save_embedded_reference", savedOk,
                                {{"error", error}, {"result", saved}})) return;
        std::error_code ec;
        std::filesystem::copy_file(savedPath, s.reopened,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (!meshReferenceCheck("copy_for_fresh_open", !ec, {{"error", ec.message()}})) return;
        const bool removed = std::filesystem::remove(s.source, ec);
        if (!meshReferenceCheck("remove_scan_source", removed && !ec, {{"error", ec.message()}})) return;
        st.requestOpenPath = s.reopened;
        ++s.step;
        return;
    }
    case 5: {
        if (!st.requestOpenPath.empty() || st.rebuildsInFlight || st.rpc.busy() ||
            !st.isActiveMirrorDoc() || st.activeTab < 0 ||
            st.docTabs[st.activeTab].path != s.reopened || !st.hasDocMesh ||
            view.docId != st.docMirror.docId() || view.loading || view.refs.empty()) return;
        const std::string reopenedId = view.refs[0].value("id", std::string());
        if (reopenedId.empty() || !ui::meshReferenceLoaded(reopenedId)) return;
        nlohmann::json mesh;
        const bool meshOk = st.worker.call("doc_mesh_ref_mesh",
            {{"doc_id", st.docMirror.docId()}, {"id", reopenedId}, {"offset_tris", 0}, {"max_tris", 10000}},
            mesh, error, 60000) && mesh.value("ok", false);
        if (!meshReferenceCheck("reopen_without_source", meshOk &&
                                mesh.value("indices", nlohmann::json::array()).size() == 36 &&
                                st.renderer && st.renderer->bodyCount() == 1 &&
                                st.renderer->meshReferenceCount() == 1,
                                {{"error", error}, {"doc", st.docMirror.docId()}})) return;
        s.settle = 8;
        ++s.step;
        return;
    }
    default:
        s.report["ok"] = true;
        s.done = true;
    }
}

bool meshReferenceShotEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_meshReference;
    if (!s.want) return false;
    ++st.frame;
    if (s.done) {
        const std::string capture = (std::filesystem::path(s.dir) / "mesh_reference.png").string();
        if (!writeBackbufferPng(capture.c_str(), dw, dh, screenshotPath)) {
            s.failed = true;
            s.report["ok"] = false;
            s.report["failure"] = "capture";
        }
        s.report["capture"] = capture;
        std::ofstream out(std::filesystem::path(s.dir) / "report.json");
        out << s.report.dump(2) << '\n';
        out.close();
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    swapScenarioFrame(st.win);
    done = s.done;
    return true;
}

}  // namespace scenario_detail
