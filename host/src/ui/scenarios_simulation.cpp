#include "scenarios_internal.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../core/sim_client.h"
#include "../renderer.h"
#include "../render/splat_renderer.h"
#include "evaluate_dialogs.h"
#include "sim_manager.h"
#include "sim/sim_interaction.h"
#include "sim_topology.h"
#include "ui_audit.h"
#include "viewport_panel.h"
#include "layout.h"
#include "settings_modal.h"
#include "../render/id_pass.h"
#include "firmware/fw_workspace.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace scenario_detail {

// ---------- simulation UI audit (CHUDWARE_SHOT=simaudit) ----------
// A UI correctness gate for the whole Simulate workspace. A 60 x 40 x 10 mm box part (plus, at the
// end, a two-part assembly for Motion) is driven through every simulation surface state via the
// public SimManager / PipingPanel / HydraulicPanel / EvaluateDialogs entry points — the same
// sim_* commands the ribbon dispatches: each study type's New Study and setup forms, the run
// panel and the Results nodes, the EM, Topology, Piping and Hydraulics panels (every form and
// the central Schematic / Plots / 3D views) and the Evaluate dialogs. Per state: wait until the
// engine and panels are idle, settle, run a ui::audit pass (ImGui test-engine item hooks see every
// item of every window: ID conflicts + horizontally clipped items, plus rendered text that is cut off
// or drawn over other text; no pointer involved), capture
// scratch/simaudit/<nn>_<state>.png, then do the same for the rest of a pane that scrolls, one
// screenful at a time (<state>_part2, _part3, ...), and rewrite scratch/simaudit/report.json {states:[{name,
// conflicts, overflows, items_seen, ...}], skipped, totals}. One "simaudit: <state> conflicts=N"
// line per state; the process exits non-zero when anything was found (or setup failed).
// CHUDWARE_SIMAUDIT_FRAMES: frames recorded per state (default 4); CHUDWARE_SIMAUDIT_MAX_FRAMES:
// per-state cap including ID-stack path resolution (default 240, 0 = unlimited).
// CHUDWARE_SIMAUDIT_ONLY: comma-separated parts of state names to audit (the others are still
// entered, since later states build on them). CHUDWARE_SIMAUDIT_PANE=min: audit with the Simulation
// Manager column at its narrowest.
enum class SaEnter { Done, Again, Skip };
struct SimAuditShot;
using SaEnterFn = std::function<SaEnter(AppState&, ui::SimManager&, SimAuditShot&)>;
using SaReadyFn = std::function<bool(AppState&, ui::SimManager&)>;

struct SaStep {
    std::string name;
    unsigned regions = 0;  // ui::audit regions reported on top of LeftPane | Floating
    SaEnterFn enter;       // Again = call next frame (multi-frame setup); Skip = reason in note
    SaReadyFn ready;       // null = engine + panels idle
    double timeoutS = 20.0;
};

struct SimAuditShot {
    bool init = false, want = false, done = false, failed = false, motionOk = false;
    int setup = 0, stage = 0, settle = 0, sub = 0, captureWait = 0, idleFrames = 0, shotNo = 0;
    int lastRibbonTab = -1, auditFrames = 4, maxFrames = 240, totalConflicts = 0, totalOverflows = 0;
    int totalCut = 0, totalOverlaps = 0;
    bool narrowPane = false, missing = false;
    std::vector<std::string> only;
    int studyBefore = 0;
    double waitStart = 0.0, subStart = 0.0, t0 = 0.0;
    int retypes = 0;  // clicks repeated because the field had not taken the focus
    size_t idx = 0;
    int part = 0;             // which screenful of the current state's scrolling pane
    ImGuiID scrolled = 0;     // that pane, and where the state itself had scrolled it to
    float scrollStart = 0.0f;
    std::string dir, capture, queued, note, asmDoc;
    std::string topoStructId;  // the structural topology study (re-selected after topology_heat_flow)
    bool meshWait = false;  // the current mesh state's preview started (waits for the SimClient)
    int partTab = -1;
    std::string schematicDoc, boardDoc;
    ImVec2 inputPoint;
    const ui::SimManager* partSm = nullptr;  // the box part's manager (motion waits for the re-seat)
    nlohmann::json faces = nlohmann::json::object();
    nlohmann::json report;
    std::vector<SaStep> steps;
};
static SimAuditShot g_sa;

// Ribbon tab indices of the per-type simulation tabs (widgets/ribbon.cpp kRibbonTabs[] 13..19).
constexpr double kSaIdleTimeoutS = 20.0;
constexpr double kSaSearchTimeoutS = 40.0;  // scrolling a long form through a very low pane

static void saWriteReport(SimAuditShot& A) {
    A.report["total_conflicts"] = A.totalConflicts;
    A.report["total_overflows"] = A.totalOverflows;
    A.report["total_cut_text"] = A.totalCut;
    A.report["total_text_overlaps"] = A.totalOverlaps;
    std::error_code ec;
    std::filesystem::create_directories(A.dir, ec);
    std::ofstream out(A.dir + "/report.json", std::ios::trunc);
    out << A.report.dump(2) << '\n';
}

static void saFail(const std::string& code, const std::string& detail) {
    SimAuditShot& A = g_sa;
    std::printf("simaudit: FAILED [%s] %s\n", code.c_str(), detail.c_str());
    std::fflush(stdout);
    A.report["failure"] = {{"code", code}, {"detail", detail}};
    A.report["navigation_at_failure"] = shotNavigationEvidence();
    A.failed = true;
    A.done = true;
    A.queued.clear();
    A.capture = A.dir + "/simaudit_FAILED.png";
}

// A control the audit could not reach fails the run, but the later states still get audited.
static void saMissing(SimAuditShot& A, const std::string& name, const std::string& control) {
    A.report["missing_controls"].push_back({{"name", name}, {"control", control}});
    A.report["navigation_at_missing"] = shotNavigationEvidence();
    A.missing = true;
    std::printf("simaudit: %s MISSING CONTROL (%s)\n", name.c_str(), control.c_str());
    std::fflush(stdout);
}

static void saSkip(SimAuditShot& A, const std::string& name, const std::string& why) {
    A.report["skipped"].push_back({{"name", name}, {"reason", why}});
    std::printf("simaudit: %s SKIPPED (%s)\n", name.c_str(), why.c_str());
    std::fflush(stdout);
}

static bool saIdle(AppState& st, ui::SimManager& sm) {
    return !st.rpc.busy() && !sm.piping().busy() && !sm.hydraulic().busy();
}

// The box face of `role` lands in st.selection exactly as a viewport click resolves it.
static void saPick(AppState& st, const SimAuditShot& A, const char* role) {
    st.selection.clear();
    if (!A.faces.contains(role)) return;
    core::SelItem it;
    it.hit.body_id = 1;
    it.hit.kind = render::PickKind::Face;
    it.hit.topo_id = A.faces[role]["tid"].get<uint32_t>();
    it.selector = A.faces[role]["sel"].dump();
    it.pending_resolve = false;
    st.selection.mutableItems().push_back(it);
}

// The ribbon command on `tab`, re-asserting the tab (study commands keep whatever tab was up).
static void saRun(AppState& st, ui::SimManager& sm, int tab, const char* cmd) {
    if (tab >= 0) st.ribbonTab = tab;
    sm.handleCommand(st, cmd);
    if (tab >= 0) st.ribbonTab = tab;
}

// Why the last Run was refused: SimManager::run only toasts + logs the gate ("[sim] run blocked:
// …" / "[motion] run blocked: …"), it never sets st.status. "Run refused: <reason>" from the
// newest such log line (the refusal that just happened logs one).
std::string saRunRefusal(AppState& st) {
    std::lock_guard<std::mutex> lk(st.logMtx);
    for (auto it = st.log.rbegin(); it != st.log.rend(); ++it) {
        const size_t p = it->find("run blocked:");
        if (p == std::string::npos) continue;
        const size_t b = it->find_first_not_of(' ', p + 12);
        return "Run refused: " + (b == std::string::npos ? std::string("(no reason logged)") : it->substr(b));
    }
    return "Run refused (no reason logged)";
}

static SaStep saCmd(const char* name, int tab, const char* cmd, unsigned regions = 0) {
    SaStep s;
    s.name = name;
    s.regions = regions;
    s.enter = [tab, cmd](AppState& st, ui::SimManager& sm, SimAuditShot&) {
        saRun(st, sm, tab, cmd);
        return SaEnter::Done;
    };
    return s;
}

// Public commands open the form; real pointer input opens the expanded disclosure/palette.
// Cards/popovers retain the semantic Openable/Opened proof from their completed-frame annotation.
static SaStep saExpanded(const char* name, int tab, const char* cmd, const char* title, unsigned regions = 0,
                  const char* setupTitle = nullptr) {
    SaStep step;
    step.name = name;
    step.regions = regions;
    step.enter = [name, tab, cmd, title, setupTitle](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        ui::audit::observedItems();
        ImGuiIO& io = ImGui::GetIO();
        if (std::strncmp(name, "firmware_workspace", 18) == 0)
            st.activeWorkspace = AppState::Workspace::Firmware;
        if (A.sub == 0) {
            io.AddKeyEvent(ImGuiKey_Escape, true);
            g_simNavigation = ShotNavigation();
            A.subStart = pipingNow();
            if (A.report["expansions"].is_object()) A.report["expansions"].erase(name);
            if (cmd) saRun(st, sm, tab, cmd);
            A.sub = 1;
            // A palette can cover the parent's wheel target. Dismiss it with a real
            // click on the already selected ribbon tab before revealing the next control.
            if (tab >= 0 && ImGui::IsPopupOpen(nullptr,
                    ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
                const char* tabLabel = tab == kSaTabStatic ? "Static" : tab == kSaTabModal ? "Modal" :
                    tab == kSaTabFlow ? "Flow" : tab == kSaTabThermal ? "Thermal" :
                    tab == kSaTabFatigue ? "Fatigue" : tab == kSaTabMotion ? "Motion" :
                    tab == kSaTabEm ? "EM" : nullptr;
                if (const auto* control = tabLabel ? shotItem(tabLabel, true, "##RibbonBar") : nullptr) {
                    A.inputPoint = shotPoint(*control);
                    io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
                    io.AddMouseButtonEvent(0, true);
                    A.sub = -1;
                }
            }
            return SaEnter::Again;
        }
        if (A.sub == -1) {
            io.AddKeyEvent(ImGuiKey_Escape, false);
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
            io.AddMouseButtonEvent(0, false);
            A.sub = 1;
            return SaEnter::Again;
        }
        if (A.sub == -3) {
            const auto* control = shotItem(setupTitle);
            if (!control) { A.sub = 1; return SaEnter::Again; }
            A.inputPoint = shotPoint(*control);
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
            io.AddMouseButtonEvent(0, true);
            A.sub = -2;
            return SaEnter::Again;
        }
        if (A.sub == -2) {
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
            io.AddMouseButtonEvent(0, false);
            A.sub = 6;
            return SaEnter::Again;
        }
        if (pipingNow() - A.subStart > kSaSearchTimeoutS) {
            saMissing(A, name, title);
            return SaEnter::Done;
        }
        auto annotatedOpen = [&]() {
            const auto* item = shotItem(title);
            if (!item || !item->value("openable", false) || !item->value("opened", false)) return false;
            A.report["expansions"][name] = {{"control", *item}, {"proof", "Openable/Opened"}};
            return true;
        };
        if (A.sub == 1 || A.sub == 6) {
            io.AddKeyEvent(ImGuiKey_Escape, false);
            if (A.sub == 1 && setupTitle) {
                if (const auto* control = shotItem(setupTitle)) {
                    A.inputPoint = shotPoint(*control);
                    io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
                    A.sub = -3;
                    return SaEnter::Again;
                }
                shotScrollTo(setupTitle);
                return SaEnter::Again;
            }
            if (annotatedOpen()) return SaEnter::Done;
            if (const auto* item = shotItem(title)) {
                A.inputPoint = shotPoint(*item);
                io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
                A.sub = 2;
                return SaEnter::Again;
            }
            shotScrollTo(title);
            return SaEnter::Again;
        }
        if (A.sub == 2) {
            const auto* item = shotItem(title);
            if (!item) { A.sub = 1; return SaEnter::Again; }
            A.inputPoint = shotPoint(*item);
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
            io.AddMouseButtonEvent(0, true);
            A.sub = 3;
            return SaEnter::Again;
        }
        if (A.sub == 3) {
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
            io.AddMouseButtonEvent(0, false);
            A.sub = 4;
            return SaEnter::Again;
        }
        if (annotatedOpen()) return SaEnter::Done;
        // Observe the post-release disclosure state instead of assuming a click opened it.
        A.sub = 1;
        return SaEnter::Again;
    };
    return step;
}

// Real clicks on the named controls, one after the other. "=text" types into the field clicked before
// it and presses Enter; "?name" is skipped where the control after it is there already, such as the
// options of a list that a wide pane shows without a drop-down. `window` is where a control that has
// not been drawn yet is looked for.
static SaStep saPress(const char* name, std::function<void(AppState&, ui::SimManager&)> open,
                      std::vector<std::string> controls, const char* window = nullptr) {
    SaStep s;
    s.name = name;
    s.enter = [name, open, controls, window](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        ui::audit::observedItems();
        ImGuiIO& io = ImGui::GetIO();
        if (A.sub == 0) {
            g_simNavigation = ShotNavigation();
            if (open) open(st, sm);
            A.subStart = pipingNow();
            A.retypes = 0;
            A.sub = 1;
            return SaEnter::Again;
        }
        constexpr int kPhases = 10;  // the last ones let the press or the entry take effect
        const size_t at = static_cast<size_t>(A.sub - 1) / kPhases;
        const int phase = (A.sub - 1) % kPhases;
        if (at >= controls.size()) return SaEnter::Done;
        const bool optional = controls[at][0] == '?';
        const std::string control = controls[at].substr(optional ? 1 : 0);
        if (optional && phase == 0 && !shotItem(control.c_str()) && shotItem(controls[at + 1].c_str())) {
            A.sub += kPhases;
            return SaEnter::Again;
        }
        if (control[0] == '=') {
            if (phase == 0 && !io.WantTextInput) {  // the click before did not reach the field
                if (++A.retypes > 5) {
                    saMissing(A, name, control);
                    return SaEnter::Done;
                }
                A.sub -= kPhases;
                return SaEnter::Again;
            }
            if (phase == 0) io.AddInputCharactersUTF8(control.c_str() + 1);
            else if (phase == 2) io.AddKeyEvent(ImGuiKey_Enter, true);
            else if (phase == 3) io.AddKeyEvent(ImGuiKey_Enter, false);
        } else if (phase == 0) {
            const auto* item = shotItem(control.c_str(), true, window);
            if (!item) item = shotItem(control.c_str());  // a popup opened by the press before
            if (!item) {
                if (pipingNow() - A.subStart > kSaSearchTimeoutS) {
                    saMissing(A, name, control);
                    return SaEnter::Done;
                }
                shotScrollTo(control.c_str(), shotItem(control.c_str(), false) ? nullptr : window);
                return SaEnter::Again;
            }
            A.inputPoint = shotPoint(*item);
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
        } else if (phase == 2 || phase == 3) {
            if (phase == 2) {
                // The pane may still be scrolling to what the command selected: press only where
                // the control still is.
                const auto* item = shotItem(control.c_str(), true, window);
                if (!item) item = shotItem(control.c_str());
                const ImVec2 now = item ? shotPoint(*item) : ImVec2(-1.0f, -1.0f);
                if (std::fabs(now.x - A.inputPoint.x) > 1.0f || std::fabs(now.y - A.inputPoint.y) > 1.0f) {
                    A.sub -= 2;
                    return SaEnter::Again;
                }
            }
            io.AddMousePosEvent(A.inputPoint.x, A.inputPoint.y);
            io.AddMouseButtonEvent(0, phase == 2);
        }
        if (phase == kPhases - 1) {
            g_simNavigation = ShotNavigation();
            A.subStart = pipingNow();
        }
        ++A.sub;
        return SaEnter::Again;
    };
    return s;
}

static SaStep saPickCmd(const char* name, int tab, const char* role, const char* cmd) {
    SaStep s;
    s.name = name;
    s.enter = [tab, role, cmd](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        saPick(st, A, role);
        saRun(st, sm, tab, cmd);
        st.selection.clear();
        return SaEnter::Done;
    };
    return s;
}

// A panel form opened by its ribbon command, then filled by the panel's own button entry point
// (an engine RPC); `act` returns false when the panel refused to start.
static SaStep saAction(const char* name, int tab, const char* cmd,
                std::function<bool(AppState&, ui::SimManager&)> act, double timeoutS,
                unsigned regions = 0) {
    SaStep s;
    s.name = name;
    s.regions = regions;
    s.timeoutS = timeoutS;
    s.enter = [tab, cmd, act](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        if (cmd) saRun(st, sm, tab, cmd);
        if (!act(st, sm)) A.note = "action not started";
        return SaEnter::Done;
    };
    return s;
}

// Hydraulic circuit the Hydraulics states run on (the hydraulics scenario's power unit).
struct SaHydComp {
    const char* type;
    const char* name;
    double x, y;
    nlohmann::json params;
};
struct SaHydHose {
    const char* net;
    std::vector<std::pair<const char*, const char*>> ends;  // component name, port
    double lengthMm, idMm, ratingBar;
};
static const std::vector<SaHydComp>& saHydComps() {
    static const std::vector<SaHydComp> k = {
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
    return k;
}
static const std::vector<SaHydHose>& saHydHoses() {
    static const std::vector<SaHydHose> k = {
        {"Pressure", {{"Pump", "P"}, {"Relief", "P"}, {"DCV 4/3", "P"}}, 800.0, 12.7, 280.0},
        {"Relief return", {{"Relief", "T"}, {"Tank", "T"}}, 600.0, 19.0, 40.0},
        {"Return", {{"DCV 4/3", "T"}, {"Tank", "T2"}}, 1200.0, 19.0, 40.0},
        {"Suction", {{"Tank", "S"}, {"Pump", "T"}}, 400.0, 25.4, 10.0},
        {"Cylinder A", {{"DCV 4/3", "A"}, {"Lift cylinder", "A"}}, 1500.0, 12.7, 280.0},
        {"Cylinder B", {{"DCV 4/3", "B"}, {"Lift cylinder", "B"}}, 1500.0, 12.7, 280.0},
    };
    return k;
}

// Base + arm parts, an assembly with the arm on a distance mate (the motion scenario's rig).
// Synchronous worker calls; "" on success, else the reason.
static std::string saBuildMotionAssembly(AppState& st, SimAuditShot& A) {
    auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
    auto makePart = [&](const char* name, double l, double w, double h, const std::string& path) -> std::string {
        nlohmann::json res, ap, sv, cl;
        std::string err;
        if (!st.worker.call("doc_new", {{"kind", "part"}, {"name", name}}, res, err)) return "doc_new: " + err;
        const std::string did = res.value("doc_id", std::string());
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", name}, {"suppressed", false},
            {"params", {{"length", dim(l)}, {"width", dim(w)}, {"height", dim(h)}, {"centered", true}}},
            {"refs", nlohmann::json::object()}}}});
        if (!st.worker.call("doc_apply_ops", {{"doc_id", did}, {"base_revision", res.value("revision", 0)}, {"ops", ops}},
                            ap, err))
            return "doc_apply_ops: " + err;
        if (!st.worker.call("doc_save", {{"doc_id", did}, {"path", path}}, sv, err)) return "doc_save: " + err;
        st.worker.call("doc_close", {{"doc_id", did}}, cl, err);
        return "";
    };
    const std::string basePath = A.dir + "/simaudit_motion_base.step+";
    const std::string armPath = A.dir + "/simaudit_motion_arm.step+";
    std::string why = makePart("Base", 60, 40, 10, basePath);
    if (why.empty()) why = makePart("Arm", 10, 10, 50, armPath);
    if (!why.empty()) return why;
    std::string err;
    if (!st.docMirror.newAssembly(st.worker, err)) return "new_assembly: " + err;
    // Seat the assembly's tab + DocSession now, as the tree toolbar's New Assembly does. Without
    // it the mate's synchronous mesh load below parked the assembly mesh on the PART's session
    // (the tab only appeared on the next frame's ensureActiveTab, with an empty cache), so Motion's
    // Run stayed refused with "Assembly geometry is still loading".
    st.clearViewportForNewDoc();
    st.addDocTab(/*isAssembly=*/true);
    A.asmDoc = st.docMirror.docId();
    const nlohmann::json off = nlohmann::json::array({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 60, 0, 0, 0, 1});
    auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", basePath}}}, {"name", "Ground"}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", armPath}}}, {"name", "Arm"}, {"fixed", false},
         {"transform", off}},
    }));
    const std::string k1 = r.id_map.value("$0", std::string()), k2 = r.id_map.value("$1", std::string());
    if (!r.ok || k1.empty() || k2.empty()) return "component insert: " + r.error_message;
    const nlohmann::json refs = nlohmann::json::array({
        {{"component", k1}, {"selector", {{"kind", "face"}, {"centroid", nlohmann::json::array({0.0, 0.0, 5.0})}}}},
        {{"component", k2}, {"selector", {{"kind", "face"}, {"centroid", nlohmann::json::array({0.0, 0.0, 25.0})}}}},
    });
    auto m = st.docMirror.applyOps(st.worker, nlohmann::json::array({{
        {"op", "asm_add_mate"},
        {"mate", {{"type", "distance"}, {"value", dim(60.0)}, {"align", "aligned"}, {"suppressed", false}, {"refs", refs}}},
    }}));
    if (!m.ok || m.id_map.value("$0", std::string()).empty()) return "distance mate: " + m.error_message;
    // The newest tessellation (the mate's, else the insert's) becomes the assembly's viewport mesh;
    // without one the pushed doc.changed refresh loads it (motion_run waits for it, bounded).
    const std::string& aicm = !m.aicm_path.empty() ? m.aicm_path : r.aicm_path;
    std::string le;
    if (!aicm.empty() && !st.loadDocMesh(aicm, le)) return "assembly mesh: " + le;
    return "";
}

static void saBuildSteps(SimAuditShot& A) {
    using HP = ui::HydraulicPanel;
    const unsigned VP = ui::audit::RegionViewport;
    const int topoTab = AppState::RT_Topology;
    const int pipeTab = ui::kRibbonTabPiping;
    const int hydTab = ui::kRibbonTabHydraulics;
    std::vector<SaStep>& S = A.steps;
    // sim_mesh meshes + shows the wireframe only when the SimClient is free (a still-running
    // solve keeps it busy), so the state waits for the SimClient only when the preview started.
    auto mesh = [&](const char* name, int tab) {
        SaStep s;
        s.name = name;
        s.timeoutS = 30.0;
        s.enter = [tab](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
            A.meshWait = !(st.simClient && st.simClient->busy());
            saRun(st, sm, tab, "sim_mesh");
            return SaEnter::Done;
        };
        s.ready = [](AppState& st, ui::SimManager& sm) {
            return saIdle(st, sm) && !(g_sa.meshWait && st.simClient && st.simClient->busy());
        };
        S.push_back(std::move(s));
    };
    auto custom = [&](const char* name, unsigned regions, SaEnterFn enter, SaReadyFn ready = nullptr,
                      double timeoutS = kSaIdleTimeoutS) {
        SaStep s;
        s.name = name;
        s.regions = regions;
        s.enter = std::move(enter);
        s.ready = std::move(ready);
        s.timeoutS = timeoutS;
        S.push_back(std::move(s));
    };

    // ---- Simulation Manager + Static ----
    custom("sim_manager_empty", VP, [](AppState& st, ui::SimManager&, SimAuditShot&) {
        st.ribbonTab = kSaTabStatic;
        return SaEnter::Done;
    });
    custom("new_study_picker", 0, [](AppState& st, ui::SimManager& sm, SimAuditShot&) {
        st.ribbonTab = kSaTabStatic;
        sm.shotForcePicker = true;  // the "+ New Study" picker, held open
        return SaEnter::Done;
    });
    S.push_back(saCmd("static_new", kSaTabStatic, "sim_new_static"));
    custom("static_material", 0, [](AppState& st, ui::SimManager& sm, SimAuditShot&) {
        saRun(st, sm, kSaTabStatic, "sim_material");
        sm.configureActive(st, 0.2f, "steel_1018");  // persisted before the run state
        return SaEnter::Done;
    });
    S.push_back(saPickCmd("static_fixture", kSaTabStatic, "min_x", "sim_fixture"));
    S.push_back(saPickCmd("static_force", kSaTabStatic, "max_x", "sim_load_force"));
    S.push_back(saPickCmd("static_pressure", kSaTabStatic, "max_z", "sim_load_pressure"));
    mesh("static_mesh", kSaTabStatic);
    S.push_back(saExpanded("static_mesh_advanced", kSaTabStatic, "sim_mesh", "Advanced"));
    S.push_back(saExpanded("static_mesh_adaptive", kSaTabStatic, nullptr, "Adaptive refinement"));
    S.push_back(saCmd("static_complete_parameters", kSaTabStatic, "sim_parameters"));
    // The Run page is captured WHILE the solve is in flight (progress + Cancel); the result lands
    // during static_results, which waits for the colormap.
    custom("static_run", 0,
           [](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
               saRun(st, sm, kSaTabStatic, "sim_run");
               if (!sm.runUi().running && !st.colormapOn)
                   A.note = saRunRefusal(st);
               return SaEnter::Done;
           },
           [](AppState& st, ui::SimManager& sm) {
               return sm.runUi().running || st.colormapOn || !g_sa.note.empty();
           }, 25.0);
    custom("static_results", VP,
           [](AppState& st, ui::SimManager& sm, SimAuditShot&) {
               saRun(st, sm, kSaTabStatic, "sim_results");
               return SaEnter::Done;
           },
           [](AppState& st, ui::SimManager&) { return st.colormapOn; }, 25.0);
    // Every kind of field at once: contact, a material of the study's own and an agent's keys.
    const auto edited = [&](const char* name, int tab, const char* cmd,
                            std::function<void(nlohmann::json&)> edit) {
        custom(name, 0, [tab, cmd, edit](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
            auto definition = sm.activeStudyDefinition();
            edit(definition);
            std::string error;
            if (!sm.configureActiveStudy(st, definition, error)) {
                if (A.sub == 0) { A.sub = 1; A.subStart = pipingNow(); }
                if (pipingNow() - A.subStart < kSaIdleTimeoutS) return SaEnter::Again;
                A.note = "not saved: " + error;
            }
            saRun(st, sm, tab, cmd);
            return SaEnter::Done;
        });
    };
    const auto filled = [&](const char* name, int tab, const char* cmd, nlohmann::json extra) {
        edited(name, tab, cmd, [extra](nlohmann::json& definition) { definition.merge_patch(extra); });
    };
    const nlohmann::json ownMaterial = {{"name", "Test steel"}, {"E_mpa", 210000.0}, {"nu", 0.3},
        {"density_g_cm3", 7.85}, {"yield_mpa", 250.0}, {"plasticity", {{"enabled", true}}}};
    filled("static_filled_parameters", kSaTabStatic, "sim_parameters",
           {{"contact", {{"enabled", true}, {"max_gap_mm", 0.2}, {"friction", 0.15},
                         {"friction_pairs", nlohmann::json::array({nlohmann::json::array({1, 2, 0.3})})}}},
            {"metadata", {{"owner", "agent"}, {"probe_depth_mm", 4.5}, {"checked", true}}}});
    filled("static_filled_material", kSaTabStatic, "sim_material", {{"material", ownMaterial}});
    edited("static_material_per_body", kSaTabStatic, "sim_material", [ownMaterial](nlohmann::json& definition) {
        nlohmann::json metal = ownMaterial;
        metal.erase("plasticity");
        definition["material"] = {{"default", metal}, {"per_body", {{"1", metal}}},
                                  {"plasticity", {{"enabled", true}, {"hardening_mpa", 2000.0}}}};
    });

    // The rows that name bodies: one pair glued, one pair touching.
    filled("static_body_pairs", kSaTabStatic, "sim_parameters",
           {{"contact", nullptr}, {"interfaces", {{"bonded", nlohmann::json::array({nlohmann::json::array({1, 2})})},
                              {"contact", nlohmann::json::array({nlohmann::json::array({1, 2})})}}}});

    // ---- Modal ----
    S.push_back(saCmd("modal_new", kSaTabModal, "sim_new_modal"));
    S.push_back(saCmd("modal_material", kSaTabModal, "sim_material"));
    S.push_back(saPickCmd("modal_fixture", kSaTabModal, "min_x", "sim_fixture"));
    S.push_back(saPickCmd("modal_force", kSaTabModal, "max_x", "sim_load_force"));
    S.push_back(saCmd("modal_frequencies", kSaTabModal, "sim_modal_options"));
    mesh("modal_mesh", kSaTabModal);
    S.push_back(saCmd("modal_complete_parameters", kSaTabModal, "sim_parameters"));
    S.push_back(saCmd("modal_results", kSaTabModal, "sim_results"));

    // ---- Flow ----
    S.push_back(saCmd("flow_new", kSaTabFlow, "sim_new_flow"));
    S.push_back(saCmd("flow_fluid", kSaTabFlow, "sim_fluid"));
    S.push_back(saCmd("flow_boundaries", kSaTabFlow, "sim_flow_bc"));
    S.push_back(saCmd("flow_resolution", kSaTabFlow, "sim_flow_res"));
    S.push_back(saCmd("flow_complete_parameters", kSaTabFlow, "sim_parameters"));
    S.push_back(saCmd("flow_results", kSaTabFlow, "sim_results"));

    // ---- Thermal (the Thermal tab is Thermal FEA; Thermal CFD is reachable only from the picker) ----
    S.push_back(saCmd("thermal_new", kSaTabThermal, "sim_new_thermal_fea"));
    S.push_back(saPickCmd("thermal_fixed_temp", kSaTabThermal, "min_x", "sim_fixture"));
    S.push_back(saPickCmd("thermal_heat_loads", kSaTabThermal, "max_x", "sim_load_heat"));
    S.push_back(saCmd("thermal_fea_complete_parameters", kSaTabThermal, "sim_parameters"));
    // Heating over time: a list of times and a heat load that changes in steps.
    edited("thermal_heat_steps", kSaTabThermal, "sim_parameters", [](nlohmann::json& d) {
        d["transient"] = {{"t_end_s", 60.0}, {"dt_s", 0.5}, {"t_init_c", 20.0},
                          {"frame_times_s", {0.0, 12.5, 30.0, 60.0}}};
        if (d.contains("loads") && d["loads"].is_array() && !d["loads"].empty())
            d["loads"][0]["schedule"] = {{"points", {{0.0, 1.0}, {12.5, 0.25}, {30.0, 0.0}}}, {"period_s", 0.0}};
    });
    S.push_back(saCmd("thermal_results", kSaTabThermal, "sim_results"));
    S.push_back(saCmd("thermal_cfd_new", kSaTabThermal, "sim_new_thermal"));
    S.push_back(saCmd("thermal_cfd_boundaries", kSaTabThermal, "sim_flow_bc"));
    S.push_back(saCmd("thermal_cfd_complete_parameters", kSaTabThermal, "sim_parameters"));

    // ---- Fatigue ----
    S.push_back(saCmd("fatigue_new", kSaTabFatigue, "sim_new_fatigue"));
    S.push_back(saCmd("fatigue_material", kSaTabFatigue, "sim_material"));
    S.push_back(saCmd("fatigue_loading_sn", kSaTabFatigue, "sim_fatigue_setup"));
    mesh("fatigue_mesh", kSaTabFatigue);
    S.push_back(saCmd("fatigue_complete_parameters", kSaTabFatigue, "sim_parameters"));
    S.push_back(saCmd("fatigue_results", kSaTabFatigue, "sim_results"));

    // ---- study kinds reached from the "+ New Study" picker ----
    S.push_back(saCmd("buckling_new", kSaTabStatic, "sim_new_buckling"));
    S.push_back(saCmd("buckling_complete_parameters", kSaTabStatic, "sim_parameters"));
    S.push_back(saCmd("contact_new", kSaTabStatic, "sim_new_contact"));
    S.push_back(saCmd("contact_complete_parameters", kSaTabStatic, "sim_parameters"));
    S.push_back(saCmd("freq_response_new", kSaTabModal, "sim_new_freqresp"));
    S.push_back(saCmd("freq_response_complete_parameters", kSaTabModal, "sim_parameters"));

    // Lists as long as measured data: they are shown in pages.
    edited("freq_response_long_lists", kSaTabModal, "sim_parameters", [](nlohmann::json& d) {
        d["sweep_hz"] = nlohmann::json::array();
        for (int i = 0; i < 300; ++i) d["sweep_hz"].push_back(10.0 + 12.345 * i);
        d["psd_breakpoints"] = nlohmann::json::array();
        for (int i = 0; i < 25; ++i) d["psd_breakpoints"].push_back({20.0 + 80.0 * i, 0.0125 + 0.001 * i});
    });

    // ---- EM (the first command probes the em_* backend, so it is issued again once answered) ----
    custom("em_eigenmode", 0, [](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        if (A.sub == 0) {
            saRun(st, sm, kSaTabEm, "sim_em_eigen");
            A.sub = 1;
            A.subStart = pipingNow();
            return SaEnter::Again;
        }
        if (st.rpc.busy() && pipingNow() - A.subStart < kSaIdleTimeoutS) return SaEnter::Again;
        saRun(st, sm, kSaTabEm, "sim_em_eigen");
        return SaEnter::Done;
    });
    // Time domain first, then the driven sweep the setup focus commands act on: each of ports /
    // boundaries / range then scrolls a different card of the same driven form into view.
    S.push_back(saCmd("em_time_domain", kSaTabEm, "sim_em_time"));
    S.push_back(saExpanded("em_time_exact_parameters", kSaTabEm, "sim_em_time", "Advanced parameters"));
    S.push_back(saCmd("em_freq_sweep", kSaTabEm, "sim_em_sweep"));
    S.push_back(saExpanded("em_waveguide_palette", kSaTabEm, "sim_em_sweep", "Standard waveguide palette"));
    S.push_back(saExpanded("em_sweep_exact_parameters", kSaTabEm, "sim_em_sweep", "Advanced parameters"));
    S.push_back(saCmd("em_ports", kSaTabEm, "sim_em_ports"));
    S.push_back(saCmd("em_boundaries", kSaTabEm, "sim_em_boundary"));
    S.push_back(saCmd("em_freq_range", kSaTabEm, "sim_em_range"));
    S.push_back(saCmd("em_results", kSaTabEm, "sim_em_results"));

    // ---- Topology (the capability matrix is fetched first; nothing is assumed) ----
    custom("topology_new", 0, [topoTab](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        using State = ui::topology::Capabilities::State;
        if (A.sub == 0) {
            st.ribbonTab = topoTab;
            A.sub = 1;
            A.subStart = pipingNow();
            return SaEnter::Again;
        }
        if (A.sub == 1) {
            if (sm.topologyCapabilities().state == State::Loading && pipingNow() - A.subStart < 30.0)
                return SaEnter::Again;
            if (st.rpc.busy() && pipingNow() - A.subStart < 30.0) return SaEnter::Again;
            A.studyBefore = sm.studyCount();
            saRun(st, sm, topoTab, "sim_new_topology");
            A.sub = 2;
            A.subStart = pipingNow();
            return SaEnter::Again;
        }
        if (st.rpc.busy() && pipingNow() - A.subStart < kSaIdleTimeoutS) return SaEnter::Again;
        if (st.rpc.busy() || sm.studyCount() != A.studyBefore + 1) {
            A.note = "topology study not created: " + st.status;
            return SaEnter::Done;
        }
        A.topoStructId = sm.activeStudyId();
        if (sm.topologyCapabilities().state != State::Ready)
            A.note = "topology capabilities not ready: " + sm.topologyCapabilities().error;
        return SaEnter::Done;
    });
    S.push_back(saCmd("topology_method", topoTab, "sim_topology_setup"));
    S.push_back(saCmd("topology_complete_parameters", topoTab, "sim_parameters"));
    S.push_back(saPickCmd("topology_fixture", topoTab, "min_x", "sim_fixture"));
    S.push_back(saPickCmd("topology_force", topoTab, "max_x", "sim_load_force"));
    // Heat / Flow boundaries only exist on thermal / flow physics: a second (thermal) topology
    // study with a temperature fixture, so the Boundaries page shows the heat-transfer editor.
    custom("topology_heat_flow", 0, [topoTab](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        nlohmann::json cfg = ui::topology::newTopologyConfig(sm.topologyCapabilities(), "thermal");
        if (cfg.empty()) {
            A.note = "no topology method supports thermal physics; structural Boundaries page shown";
            saRun(st, sm, topoTab, "sim_topology_boundaries");
            return SaEnter::Done;
        }
        if (A.sub == 0) {
            A.studyBefore = sm.studyCount();
            saRun(st, sm, topoTab, "sim_new_topology");
            A.sub = 1;
            A.subStart = pipingNow();
            return SaEnter::Again;
        }
        if (st.rpc.busy() && pipingNow() - A.subStart < kSaIdleTimeoutS) return SaEnter::Again;
        if (st.rpc.busy() || sm.studyCount() != A.studyBefore + 1 ||
            !sm.configureActiveTopology(st, {{"name", "Heat spreader topology"}, {"topology", cfg}})) {
            A.note = "thermal topology study not created: " + st.status;
            return SaEnter::Done;
        }
        saPick(st, A, "min_x");
        saRun(st, sm, topoTab, "sim_fixture");  // thermal physics: a temperature fixture
        st.selection.clear();
        saRun(st, sm, topoTab, "sim_topology_boundaries");
        return SaEnter::Done;
    });
    // The remaining topology states run on the structural study again.
    auto topoStep = [&](const char* name, const char* role, const char* cmd) {
        custom(name, 0, [topoTab, role, cmd](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
            if (!A.topoStructId.empty() && sm.activeStudyId() != A.topoStructId &&
                !sm.selectStudyById(st, A.topoStructId))
                A.note = "structural topology study not found";
            if (role) saPick(st, A, role);
            if (std::strcmp(cmd, "sim_topology_manufacturing") == 0 &&
                A.faces.contains("min_z")) {
                auto bed = A.faces["min_z"]["sel"];
                bed["_pick"] = {{"body", 1}, {"topo", A.faces["min_z"]["tid"]}};
                sm.configureActiveTopology(st, {
                    {"material", "pla"}, {"topology", {{"volume_fraction", 0.35}}},
                    {"build_plate", {{"faces", nlohmann::json::array({bed})}}}});
                if (!sm.applyActiveTopologyPrintProcess(st, "fdm_0.4"))
                    A.note = "FDM 0.4 print preset unavailable";
            }
            if (std::strcmp(cmd, "sim_mesh") == 0)
                A.meshWait = !(st.simClient && st.simClient->busy());
            saRun(st, sm, topoTab, cmd);
            st.selection.clear();
            return SaEnter::Done;
        });
    };
    topoStep("topology_preserve", "max_z", "sim_topology_preserve");
    topoStep("topology_exclude", nullptr, "sim_topology_exclude");
    topoStep("topology_manufacturing", nullptr, "sim_topology_manufacturing");
    topoStep("topology_mesh", nullptr, "sim_mesh");
    S.back().timeoutS = 30.0;
    S.back().ready = [](AppState& st, ui::SimManager& sm) {
        return saIdle(st, sm) && !(g_sa.meshWait && st.simClient && st.simClient->busy());
    };
    topoStep("topology_results", nullptr, "sim_results");
    topoStep("topology_compare", nullptr, "sim_topology_compare");

    // These setups have a field for every setting; the card appears once an agent added its own.
    const auto withNote = [](ui::PipingPanel::Form form, SaStep step) {
        step.enter = [form, enter = step.enter](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
            auto setup = sm.piping().setupDefinition(form);
            std::string error;
            if (setup.value("review_note", std::string()) != "from an agent") {
                setup["review_note"] = "from an agent";
                if (!sm.piping().configureSetup(st, form, setup, error)) {
                    saFail("piping_agent_note", error);
                    return SaEnter::Done;
                }
            }
            return enter(st, sm, A);
        };
        return step;
    };
    // ---- Piping: every form; route / solve / spec / BOM through the panel's own buttons ----
    S.push_back(saCmd("piping_network", pipeTab, "sim_piping_new"));
    S.push_back(saExpanded("piping_network_advanced_parameters", pipeTab, nullptr, "Advanced parameters",
                            0));
    S.push_back(saAction("piping_route", pipeTab, "sim_piping_route",
                         [](AppState& st, ui::SimManager& sm) {
                             const double a[3] = {-400.0, 0.0, 0.0}, b[3] = {400.0, 0.0, 0.0};
                             const double dir[3] = {1.0, 0.0, 0.0};
                             sm.piping().setRouteEndpoints(a, dir, b, dir);
                             sm.piping().setRouteSpec(2.0, "40", "A106-B", 50.0);
                             return sm.piping().runRoute(st);
                         }, 60.0, VP));
    S.push_back(saAction("piping_solve", pipeTab, "sim_piping_solve",
                         [](AppState& st, ui::SimManager& sm) { return sm.piping().runSolve(st); }, 60.0));
    S.push_back(saAction("piping_spec_check", pipeTab, "sim_piping_spec",
                         [](AppState& st, ui::SimManager& sm) { return sm.piping().runSpecCheck(st); }, 60.0));
    S.push_back(saAction("piping_bom", pipeTab, "sim_piping_bom",
                         [](AppState& st, ui::SimManager& sm) { return sm.piping().runBom(st); }, 60.0));
    S.push_back(saExpanded("piping_solve_advanced_parameters", pipeTab, "sim_piping_solve", "Advanced parameters",
                            0, "Conditions"));
    S.push_back(saCmd("piping_internal_cfd", pipeTab, "sim_piping_flow"));
    S.push_back(saExpanded("piping_flow_advanced_parameters", pipeTab, "sim_piping_flow", "Advanced parameters",
                            0, "Setup"));
    S.push_back(saCmd("piping_vessel", pipeTab, "sim_piping_vessel"));
    S.push_back(withNote(ui::PipingPanel::Form::Vessel,
                         saExpanded("piping_vessel_advanced_parameters", pipeTab, "sim_piping_vessel",
                                    "Advanced parameters", 0, "Setup")));
    custom("piping_vessel_nozzles", 0, [](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        auto setup = sm.piping().setupDefinition(ui::PipingPanel::Form::Vessel);
        setup["nozzles"] = nlohmann::json::array({
            {{"name", "Manway"}, {"location", "shell"}, {"outside_diameter_mm", 508.0}, {"wall_mm", 9.53},
             {"pad_outside_diameter_mm", 812.8}, {"pad_thickness_mm", 12.7}},
            {{"name", "Steam outlet"}, {"location", "head"}, {"outside_diameter_mm", 114.3}, {"wall_mm", 6.02}}});
        std::string error;
        if (!sm.piping().configureSetup(st, ui::PipingPanel::Form::Vessel, setup, error))
            A.note = "nozzles not saved: " + error;
        return SaEnter::Done;
    });
    S.push_back(saCmd("piping_duct", pipeTab, "sim_piping_duct"));
    S.push_back(withNote(ui::PipingPanel::Form::Duct,
                         saExpanded("piping_duct_advanced_parameters", pipeTab, "sim_piping_duct",
                                    "Advanced parameters", 0, "Segments")));

    // ---- Hydraulics: build the circuit through the panel, then every side form + central view ----
    custom("hyd_circuit", VP, [hydTab](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        HP& hp = sm.hydraulic();
        if (A.sub > 0 && (hp.busy() || st.rpc.busy())) {
            if (pipingNow() - A.subStart < 60.0) return SaEnter::Again;
            A.note = "circuit build timed out at step " + std::to_string(A.sub);
            return SaEnter::Done;
        }
        if (A.sub > 1 && !hp.lastError().empty() && A.note.empty()) A.note = "refused: " + hp.lastError();
        A.subStart = pipingNow();
        const auto& comps = saHydComps();
        const auto& hoses = saHydHoses();
        if (A.sub == 0) {
            saRun(st, sm, hydTab, "sim_hyd_new");
            ++A.sub;
            return SaEnter::Again;
        }
        const int c = A.sub - 1;
        if (c < (int)comps.size()) {
            saRun(st, sm, hydTab, "sim_hyd_add");
            hp.addComponent(st, comps[c].type, comps[c].name, comps[c].x, comps[c].y, comps[c].params);
            ++A.sub;
            return SaEnter::Again;
        }
        const int h = c - (int)comps.size();
        if (h < (int)hoses.size()) {
            std::vector<std::pair<std::string, std::string>> ends;
            for (const auto& e : hoses[h].ends) ends.push_back({hp.componentIdByName(e.first), e.second});
            saRun(st, sm, hydTab, "sim_hyd_hose");
            hp.addHose(st, hoses[h].net, ends, hoses[h].lengthMm, hoses[h].idMm, hoses[h].ratingBar);
            ++A.sub;
            return SaEnter::Again;
        }
        hp.setCentralView(HP::CentralView::Schematic);
        return SaEnter::Done;
    }, nullptr, 60.0);
    S.push_back(saCmd("hyd_add_component", hydTab, "sim_hyd_add", VP));
    S.push_back(saPress("hyd_component_settings", [hydTab](AppState& st, ui::SimManager& sm) {
        saRun(st, sm, hydTab, "sim_hyd_add");
        sm.hydraulic().selectComponent3d(sm.hydraulic().componentIdByName("DCV 4/3"));
    }, {"Other settings"}, "SimulationManager"));
    S.push_back(saPress("hyd_hose_settings", [hydTab](AppState& st, ui::SimManager& sm) {
        saRun(st, sm, hydTab, "sim_hyd_add");
    }, {"Hoses", "Relief return", "More hose settings"}, "SimulationManager"));
    S.push_back(saCmd("hyd_connect", hydTab, "sim_hyd_hose"));
    S.push_back(saAction("hyd_size_cylinder", hydTab, "sim_hyd_size_cyl",
                         [](AppState& st, ui::SimManager& sm) {
                             HP& hp = sm.hydraulic();
                             hp.setCylinderInputs(hp.componentIdByName("Lift cylinder"), 63.0, 36.0, 160.0, 300.0,
                                                  100.0);
                             return hp.runSizeCylinder(st);
                         }, 60.0));
    S.push_back(saCmd("hyd_size_pump", hydTab, "sim_hyd_size_pump"));
    S.push_back(saCmd("hyd_size_motor", hydTab, "sim_hyd_size_motor"));
    S.push_back(saAction("hyd_pump_drive", hydTab, "sim_hyd_drive",
                         [](AppState& st, ui::SimManager& sm) {
                             HP& hp = sm.hydraulic();
                             hp.setDriveFromPump(hp.componentIdByName("Pump"));
                             return hp.runPumpDrive(st);
                         }, 60.0));
    S.push_back(saAction("hyd_simulate_schematic", hydTab, nullptr,
                         [](AppState& st, ui::SimManager& sm) {
                             HP& hp = sm.hydraulic();
                             hp.openSimulationSetup();
                             const std::string dcv = hp.componentIdByName("DCV 4/3");
                             hp.clearSchedule();
                             hp.addScheduleRow(0.0, dcv, "center");
                             hp.addScheduleRow(0.2, dcv, "a");
                             hp.setLoad(hp.componentIdByName("Lift cylinder"), 10000.0, 200.0);
                             hp.setDuration(3.0);
                             hp.setCentralView(HP::CentralView::Schematic);
                             return hp.runSimulate(st);
                         }, 90.0, VP));
    S.push_back(saAction("hyd_results_outcome", hydTab, nullptr,
                         [](AppState&, ui::SimManager& sm) {
                             sm.hydraulic().openResults();
                             return true;
                         }, kSaIdleTimeoutS, VP));
    S.push_back(saAction("hyd_simulate_plots", hydTab, nullptr,
                         [](AppState&, ui::SimManager& sm) {
                             sm.hydraulic().setCentralView(HP::CentralView::Plots);
                             return true;
                         }, kSaIdleTimeoutS, VP));
    S.push_back(saCmd("hyd_view_3d", hydTab, "sim_hyd_view_3d", VP));
    S.push_back(saAction("hyd_bom", hydTab, "sim_hyd_bom",
                         [](AppState& st, ui::SimManager& sm) {
                             sm.hydraulic().setCentralView(HP::CentralView::Schematic);
                             return sm.hydraulic().runBom(st);
                         }, 60.0));
    S.push_back(saAction("hyd_to_piping", hydTab, "sim_hyd_piping",
                         [](AppState& st, ui::SimManager& sm) { return sm.hydraulic().runPipingHandoff(st); },
                         60.0));
    S.push_back(saAction("hyd_simulate_setup", hydTab, nullptr,
                         [](AppState&, ui::SimManager& sm) {
                             sm.hydraulic().openSimulationSetup();
                             return true;
                         }, kSaIdleTimeoutS, VP));
    S.push_back(saExpanded("hyd_simulate_advanced_settings", hydTab, nullptr,
                            "More simulation settings", VP));
    S.push_back(saExpanded("hyd_handoff_advanced_settings", hydTab, "sim_hyd_piping",
                            "Hose and oil details", VP));

    // Author a real native schematic. The CAD manager remains active while its circuit panel
    // targets the separate schematic tab by stable identity; no probe/netlist data is fabricated.
    custom("circuit_operating_point", 0, [](AppState& st, ui::SimManager&, SimAuditShot& A) {
        if (A.sub == 0) {
            A.partTab = st.activeTab;
            nlohmann::json res;
            std::string err;
            if (!st.worker.call("ecad_design", {{"request", "RC low-pass filter with 1000 Hz cutoff"},
                                                {"name", "Simulation audit RC"}}, res, err) ||
                !res.is_object() || res.contains("code") || !res.value("ok", false)) {
                saFail("circuit_recipe", err.empty() ? res.dump() : err);
                return SaEnter::Done;
            }
            A.schematicDoc = res.value("doc_id", std::string());
            st.addEcadTab("sch", A.schematicDoc, res.value("revision", 0), "Simulation audit RC");
            st.switchToTab(A.partTab);
            A.sub = 1;
            return SaEnter::Again;
        }
        if (st.rpc.busy() || st.activeTab != A.partTab || !st.simManager) return SaEnter::Again;
        st.simManager->handleCommand(st, "sim_circuit_op");
        A.note = "Real native RC schematic; setup only, not a claimed circuit solve.";
        return SaEnter::Done;
    });
    S.push_back(saCmd("circuit_dc_sweep", -1, "sim_circuit_dc"));
    S.push_back(saCmd("circuit_ac_sweep", -1, "sim_circuit_ac"));
    S.push_back(saCmd("circuit_transient", -1, "sim_circuit_tran"));
    S.push_back(saExpanded("circuit_transient_parameters", -1, "sim_circuit_tran",
                            "Circuit parameters"));
    S.push_back(saPress("circuit_named_values", nullptr,
                        {"/new_name", "=load_resistance", "Add number", "/new_name", "=model", "Add text"},
                        "SimulationManager"));
    S.push_back(saCmd("simulate_firmware_setup", -1, "sim_firmware_setup"));
    S.push_back(saPress("simulate_firmware_checks", nullptr,
                        {"Add check", "Add check", "/checks/1/kind", "Pin period"}, "SimulationManager"));
    S.push_back(saExpanded("simulate_firmware_metadata", -1, "sim_firmware_setup",
                            "Scenario details and electrical links", 0, "GPIO edges"));
    custom("board_thermal_setup", 0, [](AppState& st, ui::SimManager&, SimAuditShot& A) {
        if (A.sub == 0) {
            nlohmann::json res, applied;
            std::string err;
            if (!st.worker.call("ecad_new", {{"kind", "pcb"}, {"name", "Simulation audit board"}}, res, err) ||
                !res.is_object() || res.contains("code")) {
                saFail("board_new", err.empty() ? res.dump() : err); return SaEnter::Done;
            }
            A.boardDoc = res.value("doc_id", std::string());
            const auto outline = nlohmann::json::array({
                {{"type", "line"}, {"p1", {0.0, 0.0}}, {"p2", {80.0, 0.0}}},
                {{"type", "line"}, {"p1", {80.0, 0.0}}, {"p2", {80.0, 50.0}}},
                {{"type", "line"}, {"p1", {80.0, 50.0}}, {"p2", {0.0, 50.0}}},
                {{"type", "line"}, {"p1", {0.0, 50.0}}, {"p2", {0.0, 0.0}}}});
            const auto ops = nlohmann::json::array({{{"op", "pcb_set_outline"},
                                                     {"closed", true}, {"shapes", outline}}});
            if (!st.worker.call("ecad_apply_ops", {{"doc_id", A.boardDoc},
                        {"base_revision", res.value("revision", 0)}, {"ops", ops}}, applied, err) ||
                applied.contains("code")) {
                saFail("board_outline", err.empty() ? applied.dump() : err); return SaEnter::Done;
            }
            // Two parts that heat it; only the regulator says how its junction follows its case.
            nlohmann::json read, swapped;
            if (!st.worker.call("ecad_tree", {{"doc_id", A.boardDoc}}, read, err) || !read.contains("tree")) {
                saFail("board_read", err.empty() ? read.dump() : err); return SaEnter::Done;
            }
            nlohmann::json board = read["tree"];
            const auto part = [&](const char* id, const char* ref, double x, double pad, double watts,
                                  nlohmann::json jc, double tjMax) {
                board["footprints"].push_back(
                    {{"id", id}, {"ref", ref}, {"fpid", std::string("Audit:") + ref}, {"pos", {x, 25.0}},
                     {"angle", 0.0}, {"side", "top"}, {"fields", {{"height", 2.0}}},
                     {"pads", nlohmann::json::array({{{"id", "p1"}, {"number", "1"}, {"pin", "1"},
                         {"pos", {0.0, 0.0}}, {"angle", 0.0}, {"shape", "rect"}, {"size", {pad, pad}},
                         {"type", "smd"}, {"layers", nlohmann::json::array({"F.Cu"})}}})},
                     {"eng_overrides",
                      {{"power_w", {{"typ", watts}, {"max", watts}}},
                       {"theta_c_per_w", {{"ja", nullptr}, {"jc", jc}}},
                       {"limits_c", {{"tj_max", tjMax}, {"ta_max", nullptr}}},
                       {"sources", nlohmann::json::array({"simulation audit fixture"})}}}});
            };
            part("fp1", "U1", 25.0, 6.0, 1.5, 5.0, 125.0);
            part("fp2", "U2", 60.0, 4.0, 0.3, nullptr, 105.0);
            if (!st.worker.call("ecad_swap_doc", {{"doc_id", A.boardDoc}, {"doc", board},
                        {"base_revision", applied.value("revision", 0)}}, swapped, err) ||
                swapped.contains("code")) {
                saFail("board_parts", err.empty() ? swapped.dump() : err); return SaEnter::Done;
            }
            st.addEcadTab("pcb", A.boardDoc, swapped.value("revision", 0), "Simulation audit board");
            st.switchToTab(A.partTab);
            A.sub = 1;
            return SaEnter::Again;
        }
        if (st.rpc.busy() || st.activeTab != A.partTab || !st.simManager) return SaEnter::Again;
        st.activeWorkspace = AppState::Workspace::Simulate;  // opening the board left it on Electronics
        st.simManager->handleCommand(st, "sim_board_thermal_setup");
        A.note = "Real outlined PCB with two powered parts; not solved yet.";
        return SaEnter::Done;
    });
    // A real solve: the button changes its name only when a solved result is on the page.
    S.push_back(saPress("board_thermal_solved", nullptr, {"Send board to thermal FEA"}, "SimulationManager"));
    S.back().timeoutS = 300.0;
    S.back().ready = [](AppState& st, ui::SimManager&) {
        // The board's own temperatures are in the view, not the part that happens to be open.
        return !st.rpc.busy() && shotItem("Re-send board") != nullptr && st.docMeshHasScalar &&
               st.legendTitle == "Temperature";
    };
    S.push_back(saPress("board_thermal_over_time",
                        [](AppState& st, ui::SimManager&) {
                            st.simManager->handleCommand(st, "sim_board_thermal_setup");  // back to Setup
                        },
                        {"?/transient", "Over time", "/transient/frame_times_s/add", "/transient/frame_times_s/add"},
                        "SimulationManager"));
    custom("firmware_workspace_interactive_setup", VP, [](AppState& st, ui::SimManager&, SimAuditShot& A) {
        ui::firmware::seedFirmwareShotFixture();
        ui::firmware::openFirmwareEmulationSetup();
        st.activeWorkspace = AppState::Workspace::Firmware;
        A.note = "Explicit workspace rendering fixture with editable native tracks; emulator NOT RUN.";
        return SaEnter::Done;
    });
    S.push_back(saExpanded("firmware_workspace_metadata", -1, nullptr,
                            "Scenario details and electrical links", VP));

    // ---- Evaluate dialogs over the Simulate workspace ----
    auto evalStep = [&](const char* name, const char* cmd, const char* pickRole) {
        custom(name, 0, [cmd, pickRole](AppState& st, ui::SimManager&, SimAuditShot& A) {
            if (!st.evaluateDialogs) {
                A.note = "no Evaluate dialogs for the active document";
                return SaEnter::Skip;
            }
            if (pickRole) saPick(st, A, pickRole);
            st.evaluateDialogs->handleCommand(st, cmd);
            return SaEnter::Done;
        });
    };
    evalStep("eval_mass_properties", "eval_mass_props", nullptr);
    evalStep("eval_section_properties", "eval_section_props", nullptr);
    evalStep("eval_measure", "eval_measure", "max_z");

    // ---- Motion (needs an assembly with a drivable mate: built here, last) ----
    custom("motion_new", 0, [](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        if (A.sub == 0) {
            st.selection.clear();
            A.partSm = &sm;
            const std::string why = saBuildMotionAssembly(st, A);
            if (!why.empty()) {
                A.note = "assembly setup failed: " + why;
                return SaEnter::Skip;
            }
            A.sub = 1;
            A.subStart = pipingNow();
            return SaEnter::Again;
        }
        if (A.sub == 1) {
            // The assembly's own SimManager must be seated and the engine idle before newStudy.
            if ((st.docMirror.docId() != A.asmDoc || &sm == A.partSm || st.rpc.busy()) &&
                pipingNow() - A.subStart < kSaIdleTimeoutS)
                return SaEnter::Again;
            A.studyBefore = sm.studyCount();
            saRun(st, sm, kSaTabMotion, "sim_new_motion");
            A.sub = 2;
            A.subStart = pipingNow();
            return SaEnter::Again;
        }
        if (st.rpc.busy() && pipingNow() - A.subStart < kSaIdleTimeoutS) return SaEnter::Again;
        A.motionOk = !st.rpc.busy() && sm.studyCount() == A.studyBefore + 1;
        if (!A.motionOk) A.note = "Motion study was not created: " + st.status;
        else sm.configureActiveMotion(st, 60.0f, 100.0f, 24);
        return SaEnter::Done;
    });
    auto motionStep = [&](const char* name, const char* cmd, unsigned regions, SaReadyFn ready, double timeoutS) {
        custom(name, regions, [cmd](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
            if (!A.motionOk) {
                A.note = "no Motion study (see motion_new)";
                return SaEnter::Skip;
            }
            saRun(st, sm, kSaTabMotion, cmd);
            return SaEnter::Done;
        }, std::move(ready), timeoutS);
    };
    motionStep("motion_driver_time", "sim_motion_setup", 0, nullptr, kSaIdleTimeoutS);
    motionStep("motion_complete_parameters", "sim_parameters", 0, nullptr, kSaIdleTimeoutS);
    // Run: first wait (bounded) until the assembly's parsed viewport mesh is cached on its session
    // (Motion samples that mesh and refuses Run until it exists), then
    // re-issue Run every 0.5 s while the engine finishes the setup saves. A mesh that never lands
    // or a refusal that outlasts the timeout is reported in the state note.
    custom("motion_run", 0, [](AppState& st, ui::SimManager& sm, SimAuditShot& A) {
        constexpr double kMeshTimeoutS = 30.0;
        if (!A.motionOk) {
            A.note = "no Motion study (see motion_new)";
            return SaEnter::Skip;
        }
        const double now = pipingNow();
        if (A.sub == 0) {
            A.sub = 1;
            A.subStart = now;
            A.waitStart = 0.0;
        }
        if (A.sub == 1) {
            const DocSession* ses = st.activeSession();
            // Study saves bump the revision without re-tessellating; Run's own gate compares the
            // geometry for that case, so only the cached mesh itself is awaited here.
            const bool meshReady = st.docMirror.docId() == A.asmDoc && ses && ses->cachedDocMesh &&
                                   !ses->cachedDocMesh->empty() && ses->cachedMirror.valid();
            if (!meshReady) {
                if (now - A.subStart < kMeshTimeoutS) return SaEnter::Again;
                A.note = "the assembly mesh did not load within " + std::to_string((int)kMeshTimeoutS) + " s";
                std::printf("simaudit: motion_run NOT RUN (%s)\n", A.note.c_str());
                std::fflush(stdout);
                return SaEnter::Done;
            }
            std::printf("simaudit: motion_run assembly mesh ready after %.1f s\n", now - A.subStart);
            std::fflush(stdout);
            A.sub = 2;
            A.subStart = now;
        }
        if (A.waitStart == 0.0 || now - A.waitStart >= 0.5) {
            A.waitStart = now;
            saRun(st, sm, kSaTabMotion, "sim_run");
            if (sm.runUi().running || sm.motionHasResult()) return SaEnter::Done;
        }
        if (now - A.subStart < kSaIdleTimeoutS) return SaEnter::Again;
        A.note = saRunRefusal(st);
        std::printf("simaudit: motion_run REFUSED (%s)\n", A.note.c_str());
        std::fflush(stdout);
        return SaEnter::Done;
    }, [](AppState& st, ui::SimManager& sm) {
        return !st.rpc.busy() && (sm.motionHasResult() || !sm.runUi().running);
    }, 30.0);
    motionStep("motion_playback", "sim_results", VP, nullptr, kSaIdleTimeoutS);

    // The form for a tool's default arguments. Last, because the Settings window stays open.
    S.push_back(saPress("settings_tool_arguments", [](AppState& st, ui::SimManager&) {
        st.openSettings = true;
        st.openSettingsTab = SettingsAiTools;
    }, {"##tool_filter", "=hydraulic_simulate", "Options", "/new_name", "=duration_s", "Add number",
        "/new_name", "=solver_note", "Add text"}, "Settings"));
}

// Part + faces, then the Simulate workspace. Returns once setup is complete (A.setup == 2).
static void saSetup(AppState& st, SimAuditShot& A) {
    if (A.setup == 0) {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { saFail("new_part", err); return; }
        auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "AuditBox"},
            {"params", {{"length", dim(60.0)}, {"width", dim(40.0)}, {"height", dim(10.0)}}},
            {"centered", true}}}});
        auto r = st.docMirror.applyOps(st.worker, ops);
        if (!r.ok) { saFail("box", r.error_message); return; }
        if (!r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
        // min_x / max_x end faces and the max_z top face, by centroid.
        double ext[3] = {1e30, 1e30, 1e30};
        const char* roles[3] = {"min_x", "max_x", "max_z"};
        for (uint32_t tid = 1; tid <= 12; ++tid) {
            std::string se;
            const std::string s = st.docMirror.resolvePick(st.worker, 1, "face", tid, se);
            if (s.empty()) continue;
            nlohmann::json o = nlohmann::json::parse(s, nullptr, false);
            if (!o.is_object() || !o.contains("centroid") || !o["centroid"].is_array() || o["centroid"].size() != 3)
                continue;
            const double key[3] = {o["centroid"][0].get<double>(), -o["centroid"][0].get<double>(),
                                   -o["centroid"][2].get<double>()};
            for (int k = 0; k < 3; ++k)
                if (key[k] < ext[k]) {
                    ext[k] = key[k];
                    A.faces[roles[k]] = {{"tid", tid}, {"sel", o}};
                }
        }
        for (const char* role : roles)
            if (!A.faces.contains(role)) { saFail("faces", std::string("no '") + role + "' face resolved"); return; }
        std::printf("simaudit: box 60x40x10 mm (rev %d), faces resolved\n", r.revision);
        std::fflush(stdout);
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        A.settle = 3;
        A.setup = 1;
        A.waitStart = pipingNow();
        return;
    }
    if (!st.simManager) {
        if (pipingNow() - A.waitStart > 30.0) saFail("no_sim_manager", "the part has no Simulation manager");
        return;
    }
    st.activeWorkspace = AppState::Workspace::Simulate;
    st.leftPaneTab = AppState::LP_Simulation;
    st.showRibbon = true;
    st.showSimulationTools = true;
    st.ribbonTab = kSaTabStatic;
    A.setup = 2;
    A.waitStart = 0.0;
    A.settle = 8;
}

// The pane of the current state with the most room that scrolls: a setup column, a popup or the
// firmware workspace.
static ImGuiWindow* saScrollPane(const std::string& state) {
    ImGuiWindow* best = nullptr;
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (!w->Active || w->Hidden || w->ScrollMax.y <= 1.0f) continue;
        const ImGuiWindow* root = w->RootWindow ? w->RootWindow : w;
        const bool popup = (root->Flags & (ImGuiWindowFlags_Popup | ImGuiWindowFlags_Modal)) != 0;
        const bool firmware = state.rfind("firmware_workspace", 0) == 0;
        if (!popup && std::strstr(w->Name, firmware ? "irmware" : "SimulationManager") == nullptr) continue;
        if (!best || w->Size.x * w->Size.y > best->Size.x * best->Size.y) best = w;
    }
    return best;
}

void simAuditTick(AppState& st) {
    SimAuditShot& A = g_sa;
    if (!A.init) {
        A.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        A.want = st.shot && mode && std::strcmp(mode, "simaudit") == 0;
        if (A.want) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            A.dir = std::string(repo ? repo : ".") + "/scratch/simaudit";
            std::error_code ec;
            std::filesystem::create_directories(A.dir, ec);
            if (const char* f = std::getenv("CHUDWARE_SIMAUDIT_FRAMES")) A.auditFrames = std::max(1, std::atoi(f));
            if (const char* f = std::getenv("CHUDWARE_SIMAUDIT_MAX_FRAMES")) A.maxFrames = std::max(0, std::atoi(f));
            if (const char* f = std::getenv("CHUDWARE_SIMAUDIT_PANE")) A.narrowPane = std::strcmp(f, "min") == 0;
            if (const char* f = std::getenv("CHUDWARE_SIMAUDIT_ONLY")) {
                std::stringstream names(f);
                for (std::string n; std::getline(names, n, ',');)
                    if (!n.empty()) A.only.push_back(n);
            }
            A.t0 = pipingNow();
            A.report = {{"scenario", "simaudit"},
                        {"ok", false},
                        {"audit", {{"detector", "imgui_test_engine_item_hooks"},
                                   {"frames", A.auditFrames},
                                   {"max_frames", A.maxFrames},
                                   {"scale", ui::uiScale},
                                   {"narrow_pane", A.narrowPane}}},
                        {"states", nlohmann::json::array()},
                        {"skipped", nlohmann::json::array()},
                        {"total_conflicts", 0},
                        {"total_overflows", 0}};
            saBuildSteps(A);
            // Surfaces that exist but are not reachable without a click or a long solve.
            saSkip(A, "static_torque",
                   "schema-reserved: the Torque ribbon row is disabled and SimManager::handleCommand has no "
                   "sim_load_torque handler");
            saSkip(A, "material_new_custom_popup",
                   "material creation is outside this simulation-setup gesture and native-parameter audit");
            saSkip(A, "solver_results_modal_flow_thermal_fatigue_em_topology_pipecfd",
                   "the audit runs only the static and motion solves (the external-flow solve is covered by "
                   "CHUDWARE_SHOT=flow); their Results nodes are audited in the no-result state");
        }
    }
    if (!A.want || A.done) return;
    if (!st.workerStarted || st.frame < 5) return;
    if (!A.capture.empty()) return;  // endFrame consumes it
    if (ui::audit::active()) return;  // the audit is recording; keep the state still
    if (A.settle > 0) { --A.settle; return; }
    if (!A.queued.empty()) {
        A.capture = A.queued;
        A.queued.clear();
        return;
    }
    if (A.setup < 2) {
        saSetup(st, A);
        return;
    }
    if (A.idx >= A.steps.size()) {
        if (st.simManager) st.simManager->shotForcePicker = false;
        A.report["ok"] = A.totalConflicts == 0 && A.totalOverflows == 0 && A.totalCut == 0 && A.totalOverlaps == 0;
        A.report["seconds"] = std::round((pipingNow() - A.t0) * 10.0) / 10.0;
        A.done = true;
        return;
    }
    if (!st.simManager) {  // the assembly's manager is re-seated after the document switch
        if (++A.idleFrames > 600) saFail("no_sim_manager", "the active document lost its Simulation manager");
        return;
    }
    A.idleFrames = 0;
    ui::SimManager& sm = *st.simManager;
    const SaStep& step = A.steps[A.idx];
    // One pixel wide: the column's own minimum width decides.
    if (const ImGuiWindow* pane = A.narrowPane ? ImGui::FindWindowByName("SimulationManager##LeftPane") : nullptr)
        ImGui::SetWindowSize(pane->Name, ImVec2(1.0f, pane->SizeFull.y));

    switch (A.stage) {
        case 0:  // the engine and panels go idle first (newStudy refuses while an RPC is in flight)
            if (A.waitStart == 0.0) A.waitStart = pipingNow();
            if (!saIdle(st, sm) && pipingNow() - A.waitStart < kSaIdleTimeoutS) return;
            A.stage = 1;
            A.sub = 0;
            A.note.clear();
            [[fallthrough]];
        case 1: {
            st.activeWorkspace = AppState::Workspace::Simulate;
            st.leftPaneTab = AppState::LP_Simulation;
            st.showRibbon = true;
            sm.shotForcePicker = false;
            const SaEnter r = step.enter(st, sm, A);
            if (A.failed || r == SaEnter::Again) return;
            if (r == SaEnter::Skip) {
                saSkip(A, step.name, A.note);
                saWriteReport(A);
                ++A.idx;
                A.stage = 0;
                A.waitStart = 0.0;
                return;
            }
            A.stage = 2;
            A.waitStart = pipingNow();
            return;
        }
        case 2: {  // settle into the state
            const bool ready = step.ready ? step.ready(st, sm) : saIdle(st, sm);
            if (!ready) {
                if (pipingNow() - A.waitStart < step.timeoutS) return;
                if (!A.note.empty()) A.note += "; ";
                A.note += "not settled after " + std::to_string((int)step.timeoutS) + " s";
            }
            const std::string perr = sm.piping().isOpen()      ? sm.piping().lastError()
                                     : sm.hydraulic().isOpen() ? sm.hydraulic().lastError()
                                                               : std::string();
            if (!perr.empty()) A.note += (A.note.empty() ? "panel: " : "; panel: ") + perr;
            A.stage = 3;
            A.settle = 8;
            return;
        }
        case 3: {  // audit
            if (!A.only.empty() && std::none_of(A.only.begin(), A.only.end(), [&](const std::string& n) {
                    return step.name.find(n) != std::string::npos; })) {
                ++A.idx;
                A.stage = 0;
                A.waitStart = 0.0;
                return;
            }
            ui::audit::AuditOptions o;
            o.regions = ui::audit::RegionLeftPane | ui::audit::RegionFloating | step.regions;
            if (A.part == 0 && st.ribbonTab != A.lastRibbonTab) {  // each ribbon tab is reported once
                o.regions |= ui::audit::RegionRibbon;
                A.lastRibbonTab = st.ribbonTab;
            }
            o.frames = A.auditFrames;
            o.maxFrames = A.maxFrames;
            const std::string name = step.name + (A.part ? "_part" + std::to_string(A.part + 1) : "");
            if (!ui::audit::begin(name, o)) { saFail("audit", "ui::audit::begin refused " + name); return; }
            A.stage = 4;
            return;
        }
        case 4: {  // record, then capture the settled state
            nlohmann::json res = ui::audit::lastResult();
            const std::string name = step.name + (A.part ? "_part" + std::to_string(A.part + 1) : "");
            char file[160];
            std::snprintf(file, sizeof(file), "%02d_%s.png", A.shotNo + 1, name.c_str());
            res["capture"] = A.dir + "/" + file;
            res["ribbon_tab"] = st.ribbonTab;
            if (!A.note.empty()) res["note"] = A.note;
            const int nc = (int)res.value("conflicts", nlohmann::json::array()).size();
            const int no = (int)res.value("overflows", nlohmann::json::array()).size();
            const int ncut = (int)res.value("cut_text", nlohmann::json::array()).size();
            const int nover = (int)res.value("text_overlaps", nlohmann::json::array()).size();
            A.totalConflicts += nc;
            A.totalOverflows += no;
            A.totalCut += ncut;
            A.totalOverlaps += nover;
            std::printf("simaudit: %s conflicts=%d overflows=%d cut_text=%d text_overlaps=%d items_seen=%d%s%s%s\n",
                        name.c_str(), nc, no, ncut, nover,
                        res.value("items_seen", 0), res.value("truncated", false) ? " (capped)" : "",
                        A.note.empty() ? "" : " note: ", A.note.c_str());
            std::fflush(stdout);
            A.report["states"].push_back(std::move(res));
            saWriteReport(A);
            A.queued = A.dir + "/" + file;
            A.settle = 1;
            ++A.shotNo;
            A.stage = 5;
            return;
        }
        case 5: {  // the rest of a scrolling pane: from its top down, then back to where it was
            constexpr int kMaxParts = 16;
            ImGuiWindow* pane = A.part ? ImGui::FindWindowByID(A.scrolled) : saScrollPane(step.name);
            if (pane && pane->Active && A.part + 1 < kMaxParts) {
                float next = pane->Scroll.y + pane->InnerClipRect.GetHeight() * 0.85f;
                if (A.part == 0) {
                    A.scrolled = pane->ID;
                    A.scrollStart = pane->Scroll.y;
                    if (A.scrollStart > 1.0f) next = 0.0f;
                }
                if (next == 0.0f || pane->Scroll.y < pane->ScrollMax.y - 1.0f) {
                    ImGui::SetScrollY(pane, ImMin(next, pane->ScrollMax.y));
                    ++A.part;
                    A.stage = 3;
                    A.settle = 8;
                    return;
                }
            }
            if (A.part && pane) ImGui::SetScrollY(pane, A.scrollStart);
            A.part = 0;
            A.scrolled = 0;
            ++A.idx;
            A.stage = 0;
            A.waitStart = 0.0;
            return;
        }
        default:
            return;
    }
}

bool simAuditEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    SimAuditShot& A = g_sa;
    if (!A.want) return false;
    ++st.frame;
    if (!A.capture.empty() && (!st.rpc.busy() || ++A.captureWait > 120)) {
        std::error_code ec;
        std::filesystem::create_directories(A.dir, ec);
        const bool last = A.done || A.idx + 1 >= A.steps.size();
        writeBackbufferPng(A.capture.c_str(), dw, dh, last ? screenshotPath : nullptr);
        A.capture.clear();
        A.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (A.done && A.capture.empty() && A.queued.empty()) {
        if (A.failed || A.missing) A.report["ok"] = false;
        saWriteReport(A);
        std::printf("simaudit: total_conflicts=%d total_overflows=%d total_cut_text=%d total_text_overlaps=%d "
                    "states=%zu skipped=%zu report=%s/report.json\n",
                    A.totalConflicts, A.totalOverflows, A.totalCut, A.totalOverlaps, A.report["states"].size(), A.report["skipped"].size(),
                    A.dir.c_str());
        std::fflush(stdout);
        const int idConflicts = ui::audit::idAuditFinish();  // CHUDWARE_IDAUDIT summary (0 when off)
        if (A.failed || A.missing || A.totalConflicts > 0 || A.totalOverflows > 0 || A.totalCut > 0 || A.totalOverlaps > 0 ||
            idConflicts > 0) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// Real input-driven simulation setup smoke. No payloads or selection entries are injected:
// the source face is found in the rendered ID buffer and the UI owns every drag and delivery.
struct SimInteractiveShot {
    bool init = false, want = false, done = false, failed = false;
    bool metadataDuringApply = false, metadataQueued = false;
    bool pipingInputVisited = false;
    int step = 0, settle = 0, gesture = 0, phase = 0, textPhase = 0, fidelityCase = 0;
    double started = 0.0, stepStarted = 0.0;
    int partTab = -1;
    double pulsedFinalC = 0.0;
    ImVec2 source, target, facePoint;
    ImGuiID sourceItemId = 0;
    render::PickHit face;
    std::string dir, capture, doc, study, text, pump, tank, mateA, mateB, dragTarget, hose, fixtureSid;
    nlohmann::json before, edited, report, faceSelector, fidelityBase, terminalFixture, terminalLoad,
                   modalReference, staticReference, staticSetup, dragOrigin, pipeBase;
    std::function<void(AppState&)> afterCapture;
};
static SimInteractiveShot g_si;

static bool siItem(const char* label, ImVec2& point, const char* window = nullptr) {
    if (const auto* item = shotItem(label, true, window)) {
        point = shotPoint(*item);
        return true;
    }
    return false;
}

static void siFail(const char* code, const std::string& detail) {
    auto& I = g_si;
    I.failed = I.done = true;
    I.report["failure"] = {{"code", code}, {"detail", detail}, {"step", I.step}};
    I.report["visible_items_at_failure"] = ui::audit::observedItems();
    I.report["navigation_at_failure"] = shotNavigationEvidence();
    I.capture = I.dir + "/FAILED.png";
    ImGui::GetIO().AddMouseButtonEvent(0, false);
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
    std::printf("siminteractive: FAILED [%s] %s\n", code, detail.c_str());
    std::fflush(stdout);
}

static void siNext() {
    auto& I = g_si;
    ++I.step;
    I.stepStarted = pipingNow();
    I.pipingInputVisited = false;
    g_simNavigation = ShotNavigation();
    I.settle = 3;
}

static bool siSeek(const char* label, ImVec2& point, const char* window = nullptr) {
    if (siItem(label, point, window)) return true;
    shotScrollTo(label, window);
    return false;
}

bool siFooterAction(const char* label, ImVec2& point) {
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("enabled", true) || !item.value("visible", false) || !shotLabel(item, label)) continue;
        const auto& native = item["native_label"].get_ref<const std::string&>();
        const auto suffix = native.find("###");
        if (suffix == std::string::npos || native.compare(suffix, std::string::npos, "###kit_af_primary") != 0) continue;
        point = shotPoint(item);
        return true;
    }
    return false;
}

static const nlohmann::json* siStatusPrefix(const char* prefix, bool visibleOnly = true) {
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("text_only", false) || (visibleOnly && !item.value("visible", false))) continue;
        const auto& label = item["label"].get_ref<const std::string&>();
        if (label.compare(0, std::strlen(prefix), prefix) == 0) return &item;
    }
    return nullptr;
}

static void siGesture(ImVec2 source, ImVec2 target, bool drag, const char* action) {
    auto& I = g_si;
    I.source = source; I.target = target; I.gesture = drag ? 2 : 1; I.phase = 0;
    I.metadataDuringApply = false; I.metadataQueued = false;
    I.sourceItemId = 0;
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("visible", false) || !item.value("enabled", true) ||
            item.value("text_only", false) || !item.value("id", 0u)) continue;
        const ImVec2 center = shotPoint(item);
        if (std::fabs(center.x - source.x) <= 1.0f &&
            std::fabs(center.y - source.y) <= 1.0f) {
            I.sourceItemId = item["id"].get<ImGuiID>();
            break;
        }
    }
    I.dragTarget.clear();
    I.report["actions"].push_back({{"action", action}, {"source", {source.x, source.y}},
                                   {"target", {target.x, target.y}},
                                   {"source_navigation", g_simNavigation.evidence}});
    ImGui::GetIO().AddMousePosEvent(source.x, source.y);
}

// Source and destination need not fit in the same scroll viewport. Start from a live source,
// then keep the real drag held while wheel-navigation exposes its live destination.
static bool siDragItems(const char* source, const char* target, const char* action) {
    ImVec2 p, q;
    if (!siSeek(source, p)) return false;
    const bool visible = siItem(target, q);
    siGesture(p, visible ? q : p, true, action);
    g_si.dragTarget = target;
    return true;
}

static bool siExpand(const char* title, const char* action) {
    const auto* item = shotItem(title, false);
    // Read real disclosure state even when scrolling its editor hides the header.
    if (item && item->value("openable", false) && item->value("opened", false)) return true;
    if (!item || !item->value("visible", false)) { shotScrollTo(title); return false; }
    const ImVec2 point = shotPoint(*item);
    siGesture(point, point, false, action);
    return false;
}

static bool siGestureTick(AppState& st) {
    auto& I = g_si;
    if (!I.gesture) return false;
    if (pipingNow() - I.stepStarted > 90.0) {
        siFail("gesture_target_timeout", shotNavigationEvidence().dump());
        return true;
    }
    ImGuiIO& io = ImGui::GetIO();
    // A queued event is not a completed input frame (ImGui may trickle a backlog).
    // Observe position/press/release before advancing; never compress a click into
    // frames that have not consumed its events.
    // Wheel/caret navigation can still move a control after its rectangle was
    // observed. Follow its live rectangle, then wait for an actual hovered frame
    // before pressing; a cursor event alone does not prove the control is ready.
    if (I.phase == 0 && I.sourceItemId) {
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("id", 0u) != I.sourceItemId) continue;
            if (!item.value("visible", false)) {
                shotScrollTo(item["label"].get_ref<const std::string&>().c_str());
                return true;
            }
            I.source = shotPoint(item);
            if (I.gesture == 1) I.target = I.source;
            I.report["actions"].back()["source"] = {I.source.x, I.source.y};
            if (I.gesture == 1)
                I.report["actions"].back()["target"] = {I.target.x, I.target.y};
            break;
        }
        if (GImGui->HoveredId != I.sourceItemId) {
            io.AddMousePosEvent(I.source.x, I.source.y);
            return true;
        }
    }
    if (I.phase == 0 &&
        (std::fabs(io.MousePos.x - I.source.x) > 2.0f ||
         std::fabs(io.MousePos.y - I.source.y) > 2.0f)) {
        io.AddMousePosEvent(I.source.x, I.source.y);
        return true;
    }
    if (I.phase == 1 && !io.MouseDown[0]) return true;
    if (I.phase == (I.gesture == 2 ? 5 : 2) && io.MouseDown[0]) return true;
    if (I.phase == 1 && I.metadataDuringApply && !I.metadataQueued) {
        // Real global discovery can arrive between press and release. It must
        // not cancel Apply; document work still has a separate blocking proof.
        st.rpc.call("fw_projects", nlohmann::json::object(), [](const core::RpcResult& r) {
            g_si.report["metadata_poll_completed"] = r.ok;
        });
        I.metadataQueued = st.rpc.busy() && !st.rpc.interactionBusy();
    }
    if (I.gesture == 2 && I.phase == 2 && !I.dragTarget.empty()) {
        ImVec2 live;
        if (!siItem(I.dragTarget.c_str(), live)) {
            shotScrollTo(I.dragTarget.c_str());
            return true;
        }
        I.target = live;
        I.dragTarget.clear();
        I.report["actions"].back()["target"] = {live.x, live.y};
        I.report["actions"].back()["navigation"] = g_simNavigation.evidence;
    }
    if (I.step == 263 && I.gesture == 2 && I.phase == 4) {
        auto& pp = st.simManager->piping();
        if (st.rpc.busy() || pp.busy()) return true;
        const auto* payload = ImGui::GetDragDropPayload();
        const auto frozen = payload && payload->DataSize > 1 ?
            nlohmann::json::parse(static_cast<const char*>(payload->Data),
                static_cast<const char*>(payload->Data) + payload->DataSize - 1, nullptr, false) :
            nlohmann::json();
        const bool immutable = frozen == I.dragOrigin &&
            !pp.acceptsSetupDrag(st, ui::PipingPanel::Form::Solve, frozen) &&
            pp.acceptsSetupDrag(st, ui::PipingPanel::Form::Solve,
                                pp.setupDragOrigin(st, ui::PipingPanel::Form::Solve));
        I.report["checks"].push_back({{"name", "piping_held_drag_origin_immutable_across_native_refresh"},
                                     {"ok", immutable}, {"evidence", frozen}});
        if (!immutable) { siFail("piping_drag_origin_not_frozen", frozen.dump()); return true; }
    }
    ++I.phase;
    const ImVec2 mouse = I.gesture == 2 && I.phase >= 3 ? I.target : I.source;
    io.AddMousePosEvent(mouse.x, mouse.y);
    if (I.phase == 1) io.AddMouseButtonEvent(0, true);
    else if (I.gesture == 2 && I.phase == 2)
        io.AddMousePosEvent(I.source.x + 12.0f, I.source.y + 2.0f);
    else if (I.gesture == 2 && I.phase == 3) io.AddMousePosEvent(I.target.x, I.target.y);
    else if (I.gesture == 2 && I.phase == 4) {
        const ImGuiPayload* payload = ImGui::GetDragDropPayload();
        if (!payload) { siFail("drag_source", "real pointer gesture produced no ImGui payload"); return true; }
        I.report["actions"].back()["payload_type"] = payload->DataType;
        if (I.step == 3) {
            const auto definition = st.simManager->activeStudyDefinition();
            const bool untouched = definition.value("fixtures", nlohmann::json::array()).empty();
            I.report["checks"].push_back({{"name", "face_preview_does_not_mutate"}, {"ok", untouched}});
            if (!untouched) { siFail("face_preview_mutated", "fixture changed before drop delivery"); return true; }
        }
        if (I.step == 263) {
            auto& pp = st.simManager->piping();
            if (std::strcmp(payload->DataType, "CHUDWARE_PIPE_PORT") != 0 || payload->DataSize <= 1) {
                siFail("piping_drag_source_type", payload->DataType); return true;
            }
            I.dragOrigin = nlohmann::json::parse(static_cast<const char*>(payload->Data),
                static_cast<const char*>(payload->Data) + payload->DataSize - 1, nullptr, false);
            if (I.dragOrigin.is_discarded() ||
                !pp.acceptsSetupDrag(st, ui::PipingPanel::Form::Solve, I.dragOrigin)) {
                siFail("piping_drag_origin_initial_context", I.dragOrigin.dump()); return true;
            }
            nlohmann::json listed, record, written;
            std::string error;
            if (!st.worker.call("sim_study_list", {{"doc_id", I.doc}}, listed, error)) {
                siFail("piping_agent_refresh_read", error); return true;
            }
            for (const auto& candidate : listed.value("studies", nlohmann::json::array()))
                if (candidate.value("id", std::string()) == pp.networkStudyId()) record = candidate;
            if (!record.is_object()) { siFail("piping_agent_refresh_record", listed.dump()); return true; }
            record["params"]["design"]["pressure_kpa"] =
                record["params"].value("design", nlohmann::json::object()).value("pressure_kpa", 1000.0) + 17.0;
            // This is a real agent-style edit in the native store while the user is dragging,
            // not an injected mirror/selection/payload. The ordinary refresh adopts it.
            if (!st.worker.call("sim_study_edit", {{"doc_id", I.doc}, {"study_id", pp.networkStudyId()},
                                                  {"study", record}}, written, error) || written.contains("code")) {
                siFail("piping_agent_refresh_edit", error.empty() ? written.dump() : error); return true;
            }
            st.simManager->markStudiesStale();
            st.simManager->refresh(st);
            I.report["piping_drag_external_edit"] = {{"native_record", record}, {"native_reply", written}};
        }
    }
    else if (I.phase == (I.gesture == 2 ? 5 : 2)) io.AddMouseButtonEvent(0, false);
    else if (I.phase >= (I.gesture == 2 ? 7 : 4)) {
        I.gesture = 0;
        I.settle = 3;
    }
    return true;
}

// Types into an input that is already under the pointer at `p`; `enter` commits it.
static bool siType(const std::string& text, ImVec2 p, bool enter, const char* action) {
    auto& I = g_si;
    ImGuiIO& io = ImGui::GetIO();
    if (I.textPhase == 0) {
        siGesture(p, p, false, action);
        I.text = text;
        I.textPhase = 1;
        return false;
    }
    if (I.textPhase == 1) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_A, true);
        I.textPhase = 2;
    } else if (I.textPhase == 2) {
        io.AddKeyEvent(ImGuiKey_A, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        I.textPhase = 3;
    } else if (I.textPhase == 3) {
        io.AddInputCharactersUTF8(I.text.c_str());
        I.textPhase = enter ? 4 : 6;
    } else if (I.textPhase == 4) {
        io.AddKeyEvent(ImGuiKey_Enter, true);
        I.textPhase = 5;
    } else if (I.textPhase == 5) {
        io.AddKeyEvent(ImGuiKey_Enter, false);
        I.textPhase = 6;
    } else {
        I.textPhase = 0;
        return true;
    }
    return false;
}

// Enters one setting of the settings form; its input is named after the setting's path.
static bool siSetting(const char* path, const char* value) {
    ImVec2 p;
    if (g_si.textPhase == 0 && !siSeek(path, p)) return false;
    return siType(value, p, true, path);
}

// Finds the input of one kit field in the study pane by the field's own ID, scrolling it into view.
// A card outside the pane draws nothing, so counting inputs would reach another field.
static bool siField(const char* field, ImVec2& p, const char* cell = "##v", int axis = -1) {
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("enabled", true) || !shotLabel(item, cell) ||
            item["window"].get_ref<const std::string&>().find("SimulationManager") == std::string::npos)
            continue;
        // PushID(field), then PushID(axis) for one cell of a vector.
        const auto scope = item["scope"].get<std::array<ImGuiID, 4>>();
        const size_t at = axis < 0 ? 3 : 2;
        if (ImHashStr(field, 0, scope[at - 1]) != scope[at]) continue;
        if (axis >= 0 && ImHashData(&axis, sizeof(axis), scope[2]) != scope[3]) continue;
        if (item["rect"] != item["full_rect"]) { shotScrollTo(field, nullptr, true, &item); return false; }
        p = shotPoint(item);
        return true;
    }
    shotScrollTo(field);
    return false;
}

// Read the live ImGui edit buffer only after a real focus gesture. This is observation, not
// mutation of the draft or a substitute for typing/Apply.
static bool siReadText(std::string& text, const char* field, const char* window = nullptr) {
    const auto* item = shotItem(field, true, window);
    if (!item) { shotScrollTo(field, window); return false; }
    const auto* state = ImGui::GetInputTextState(item->value("id", ImGuiID(0)));
    if (!state || state->TextA.empty()) return false;
    text = state->TextA.Data;
    return true;
}

static bool siFocusDraft(const char* field, const char* window = nullptr) {
    ImVec2 point;
    if (!siSeek(field, point, window)) return false;
    siGesture(point, point, false, "Inspect real rendered native parameter draft");
    return true;
}

static void siGo(int step) {
    g_si.step = step - 1;
    siNext();
}

// Returns to the piping form's input page, where its advanced settings are, and opens them.
static bool siPipingSettings() {
    auto& I = g_si;
    ImVec2 point;
    if (!I.pipingInputVisited) {
        // Pinned page tabs need one real visit, not a click every time an offscreen card is sought.
        I.pipingInputVisited = true;
        for (const char* tab : {"Conditions", "Setup", "Segments", "Design basis"}) {
            if (!siItem(tab, point)) continue;
            siGesture(point, point, false, "Return to actual piping input page");
            return false;
        }
    }
    return siExpand("Advanced parameters", "Open the advanced piping settings");
}

static bool siStudy(AppState& st, const std::string& doc, const std::string& id, nlohmann::json& found) {
    nlohmann::json list;
    std::string err;
    if (!st.worker.call("sim_study_list", {{"doc_id", doc}}, list, err, 15000) ||
        !list.is_object() || list.contains("code")) {
        siFail("study_store", err.empty() ? list.dump() : err);
        return false;
    }
    for (const auto& s : list.value("studies", nlohmann::json::array()))
        if (s.is_object() && s.value("id", std::string()) == id) { found = s; return true; }
    siFail("study_missing", id);
    return false;
}

// Finds a visible model face; `other` skips the face already held in I.face.
static bool siFacePoint(AppState& st, bool other = false) {
    auto& I = g_si;
    ImVec2 lo, hi;
    auto& probe = I.report["face_source_probe"];
    probe = {{"has_doc_mesh", st.hasDocMesh}, {"has_id_pass", st.idPass != nullptr},
             {"has_renderer", st.renderer != nullptr}, {"face_cache_count", st.faceNormalCache.size()},
             {"body_ids", st.docBodyIds}, {"body_visible", st.bodyVisible}};
    if (!st.hasDocMesh || !st.idPass || !st.renderer || !ui::viewportClearRect(lo, hi)) {
        probe["stage"] = "viewport_unavailable";
        return false;
    }
    probe["clear_rect"] = {lo.x, lo.y, hi.x, hi.y};
    ImGuiWindow* viewport = nullptr;
    for (const auto& item : ui::audit::observedItems())
        if (item.value("visible", false) && shotLabel(item, "##viewport3d")) {
            viewport = ImGui::FindWindowByName(item["window"].get_ref<const std::string&>().c_str());
            break;
        }
    if (!viewport) { probe["stage"] = "viewport_item_unavailable"; return false; }
    const auto& camera = st.renderer->camera();
    const float x0 = ImGui::GetMainViewport()->Pos.x, y0 = viewport->Pos.y;
    const int w = camera.vpWidth, h = camera.vpHeight;
    probe["camera_size"] = {w, h};
    probe["viewport_origin"] = {x0, y0};
    if (w <= 0 || h <= 0 || !st.idPass->render(camera, true)) {
        probe["stage"] = "face_buffer_unavailable";
        return false;
    }
    probe["stage"] = "no_face_in_clear_rect";
    probe["hit_counts"] = nlohmann::json::object();
    // First look clear of the edges, which snap an ordinary click; then take any face pixel.
    for (int pass = 0; pass < 2; ++pass) for (int y = 1; y < 20; ++y) for (int x = 1; x < 20; ++x) {
        const ImVec2 p(lo.x + (hi.x - lo.x) * x / 20.0f, lo.y + (hi.y - lo.y) * y / 20.0f);
        const auto hit = st.idPass->pickFinal((int)(p.x - x0), (int)(p.y - y0), w, h);
        auto& count = probe["hit_counts"][std::to_string(static_cast<int>(hit.kind))];
        count = count.is_number_integer() ? count.get<int>() + 1 : 1;
        if (hit.kind != render::PickKind::Face || !hit.body_id || !hit.topo_id) continue;
        if (other && hit == I.face) continue;
        bool inside = true;
        for (const auto& [dx, dy] : {std::pair<int, int>{-16, 0}, {16, 0}, {0, -16}, {0, 16}})
            inside = inside && st.idPass->pickFinal((int)(p.x - x0) + dx, (int)(p.y - y0) + dy, w, h) == hit;
        if (!pass && !inside) continue;
        I.facePoint = p; I.face = hit;
        probe["stage"] = "face_found";
        I.report["picked_face"] = {{"body", hit.body_id}, {"topo", hit.topo_id},
                                   {"pixel", {p.x, p.y}}};
        return true;
    }
    return false;
}

// The setup tools card on every study kind that takes face conditions: tool, face, screenshot.
struct SiToolShot { const char *command, *tool, *name; };
static constexpr SiToolShot kSiToolShots[] = {
    {"sim_new_modal", "Fixture", "tool_modal"},
    {"sim_new_modal", "Mass", "tool_modal_mass"},
    {"sim_new_static", "Mass", "tool_static_mass"},
    {"sim_new_static", "Pressure", "tool_static"},
    {"sim_new_buckling", "Force", "tool_buckling"},
    {"sim_new_fatigue", "Roller", "tool_fatigue"},
    {"sim_new_freqresp", "Fixture", "tool_freqresp"},
    {"sim_new_thermal_fea", "Fixed temperature", "tool_thermal_temperature"},
    {"sim_new_thermal_fea", "Convection", "tool_thermal_convection"},
    {"sim_new_contact", "Fixture", "tool_contact"},
    {"sim_new_topology", nullptr, "tool_topology"},
    {"sim_new_flow", nullptr, "tool_flow"},
};

void simInteractiveTick(AppState& st) {
    auto& I = g_si;
    if (!I.init) {
        I.init = true;
        const char* shot = std::getenv("CHUDWARE_SHOT");
        I.want = st.shot && shot && std::strcmp(shot, "siminteractive") == 0;
        if (I.want) {
            const char* repo = std::getenv("CHUDWARE_REPO");
            I.dir = std::string(repo ? repo : ".") + "/scratch/siminteractive";
            std::error_code ec; std::filesystem::create_directories(I.dir, ec);
            I.started = I.stepStarted = pipingNow();
            I.report = {{"scenario", "siminteractive"}, {"ok", false},
                        {"actions", nlohmann::json::array()}, {"checks", nlohmann::json::array()},
                        {"skipped", nlohmann::json::array()}, {"not_run", nlohmann::json::array()},
                        {"captures", nlohmann::json::array()},
                        {"scope", "Bounded isolated real setup gestures and canonical persistence/draft conflicts; numerical native static/modal prose/object/SID/compound, thermal, hydraulic and piping evidence. CFD null/custom-pair cases prove setup validation/persistence, not 3D CFD execution; not general solver certification"}};
            const char* daemon = std::getenv("CHUDWARE_ENGINE_DAEMON");
            if (!daemon || daemon[0] != '0') {
                siFail("isolation_required", "Use CHUDWARE_ENGINE_DAEMON=0 and short isolated XDG directories; this shot must not mutate a running user daemon.");
                return;
            }
        }
    }
    if (!I.want || I.done) return;
    ui::audit::observedItems();
    if (pipingNow() - I.started > 1200.0) { siFail("timeout", "scenario exceeded 1200 s including additional real FEA, hydraulic and piping solves"); return; }
    if (!st.workerStarted || st.frame < 5) return;
    if (siGestureTick(st)) return;
    if (I.settle > 0) { --I.settle; return; }
    // Native forms need bounded wheel/trickle-input navigation even at low offscreen render FPS.
    if (pipingNow() - I.stepStarted > 90.0) {
        siFail("step_timeout", shotNavigationEvidence().dump());
        return;
    }
    if (st.rpc.busy() || (st.simManager && !saIdle(st, *st.simManager))) return;
    if (I.afterCapture) {
        if (!I.capture.empty()) return;
        auto action = std::move(I.afterCapture);
        I.afterCapture = {};
        action(st);
        I.settle = 3;
        return;
    }
    if (I.step > 0 && (!st.simManager || st.docMirror.docId() != I.doc)) {
        if (!st.simManager) return;
        siFail("document_changed", "the isolated scenario part lost focus"); return;
    }
    auto check = [&](const char* name, bool ok, const nlohmann::json& evidence) {
        I.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
        if (!ok) siFail(name, evidence.dump());
        return ok;
    };
    auto placedAt = [&](const nlohmann::json& component, double x, double y) {
        const auto position = component.find("position");
        if (position == component.end() || !position->is_array() || position->size() != 2 ||
            !(*position)[0].is_number() || !(*position)[1].is_number()) return false;
        const auto& panel = st.simManager->hydraulic();
        const auto origin = panel.schematicScreenPosition(x, y);
        const auto unit = panel.schematicScreenPosition(x + 1.0, y + 1.0);
        const double px = (*position)[0].get<double>(), py = (*position)[1].get<double>();
        // ImGui quantizes pointer positions to whole pixels; native coordinates remain exact doubles.
        return std::isfinite(px) && std::isfinite(py) &&
               std::abs((px - x) * (unit.first - origin.first)) <= 1.0 &&
               std::abs((py - y) * (unit.second - origin.second)) <= 1.0;
    };
    ImVec2 p, q;
    switch (I.step) {
    case 0: {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { siFail("new_part", err); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        I.partTab = st.activeTab;
        auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
        auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({{
            {"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Interactive setup domain"},
            {"params", {{"length", dim(60.0)}, {"width", dim(40.0)}, {"height", dim(10.0)},
                        {"centered", true}}}, {"refs", nlohmann::json::object()}}}}}));
        if (!r.ok) { siFail("box", r.error_message); return; }
        if (!r.aicm_path.empty() && !st.loadDocMesh(r.aicm_path, err)) { siFail("mesh", err); return; }
        I.doc = st.docMirror.docId();
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation;
        st.showRibbon = st.showSimulationTools = true;
        st.settings.copilotCollapsed = true;
        st.ribbonTab = kSaTabStatic;
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        nlohmann::json fwStatus;
        std::string probeError;
        const bool fwProbe = st.worker.call("fw_status", nlohmann::json::object(), fwStatus, probeError, 10000);
        I.report["capabilities"]["firmware"] = {{"rpc_ok", fwProbe}, {"result", fwStatus}, {"error", probeError}};
        if (fwProbe && fwStatus.is_object() && !fwStatus.contains("code")) {
            const auto cortex = fwStatus.value("families", nlohmann::json::object()).value("cortex-m", nlohmann::json::object());
            if (cortex.contains("can_emulate") && cortex["can_emulate"].is_boolean() && !cortex["can_emulate"].get<bool>())
                I.report["skipped"].push_back({{"name", "firmware_cortex_m_backend"},
                    {"reason", "Native fw_status reports Cortex-M emulation unavailable."}, {"evidence", cortex}});
        }
        I.report["not_run"].push_back({{"name", "other_family_solver_execution"},
            {"reason", "External/internal CFD, circuit, EM, topology and motion checks prove setup/native store values, not solver execution. Real static/modal query/compound reruns, transient/steady thermal, hydraulic zero-length simulation, zero-load handoff and piping fluid-temperature solves are run."}});
        siNext(); break;
    }
    // ---- setup tools: click the tool then faces, select then click the tool, click again to undo
    case 1:
        st.simManager->handleCommand(st, "sim_new_modal");
        siGo(40000); break;
    case 40000:
        I.study = st.simManager->activeStudyId();
        if (I.study.empty()) { siFail("new_study", st.status); return; }
        if (!siSeek("Fixture", p) || !siFacePoint(st)) return;
        siGesture(p, p, false, "Click the Fixture tool of a modal study");
        siNext(); break;
    case 40001:
        if (!check("tool_active_after_click", st.simManager->wantsViewportFacePick(st) &&
                   !st.simManager->pickHint(st).empty(), st.simManager->pickHint(st))) return;
        siGesture(I.facePoint, I.facePoint, false, "Click a face with the Fixture tool active");
        siNext(); break;
    case 40002:
    case 40003:
    case 40006: {
        // 40002: tool then face. 40003: the same face again. 40006: face selected before the tool.
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        const auto fixtures = persisted.value("fixtures", nlohmann::json::array());
        const bool present = fixtures.size() == 1 && fixtures[0].value("_pick", nlohmann::json()) ==
            nlohmann::json({{"body", I.face.body_id}, {"topo", I.face.topo_id}});
        const bool active = st.simManager->wantsViewportFacePick(st) && st.selection.empty();
        if (I.step == 40002) {
            if (!check("modal_tool_then_face_persisted", present && active, persisted)) return;
            siGesture(I.facePoint, I.facePoint, false, "Click the same face again");
            siNext(); break;
        }
        if (I.step == 40003) {
            if (!check("modal_same_face_removed_tool_stays", fixtures.empty() && active, persisted)) return;
            ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
            siNext(); break;
        }
        if (!check("modal_select_then_tool_persisted", present && active, persisted)) return;
        if (!siSeek("Fixture", p)) return;
        siGesture(p, p, false, "Click the active Fixture tool to release it");
        siNext(); break;
    }
    case 40004:
        ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
        if (!check("escape_releases_tool", !st.simManager->wantsViewportFacePick(st), I.step)) return;
        siGesture(I.facePoint, I.facePoint, false, "Select a face with no tool active");
        siNext(); break;
    case 40005:
        if (!check("face_selected_without_tool", st.selection.size() == 1, st.selection.size())) return;
        if (!siSeek("Fixture", p)) return;
        siGesture(p, p, false, "Click the Fixture tool with a face selected");
        siNext(); break;
    case 40007:
        if (!check("tool_click_releases_tool", !st.simManager->wantsViewportFacePick(st), I.step)) return;
        st.simManager->handleCommand(st, "sim_new_static");
        siNext(); break;
    case 40008:
        I.study = st.simManager->activeStudyId();
        if (!siFacePoint(st)) return;
        I.faceSelector = {{"body", I.face.body_id}, {"topo", I.face.topo_id}};
        siGesture(I.facePoint, I.facePoint, false, "Select a face before the Force tool");
        siNext(); break;
    case 40009:
        if (!siSeek("Force", p)) return;
        siGesture(p, p, false, "Click the Force tool with a face selected");
        siNext(); break;
    case 40010:
        if (!siFacePoint(st, true)) return;
        siGesture(I.facePoint, I.facePoint, false, "Click a second face with the Force tool active");
        siNext(); break;
    case 40011:
    case 40012:
    case 40014:
    case 40016: {
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        const auto loads = persisted.value("loads", nlohmann::json::array());
        const nlohmann::json second = {{"body", I.face.body_id}, {"topo", I.face.topo_id}};
        if (I.step == 40011) {
            if (!check("static_two_faces_one_force", loads.size() == 1 && loads[0]["type"] == "force" &&
                       loads[0]["faces"].size() == 2 && loads[0]["faces"][0]["_pick"] == I.faceSelector &&
                       loads[0]["faces"][1]["_pick"] == second, persisted)) return;
            siGesture(I.facePoint, I.facePoint, false, "Click the second face again");
        } else if (I.step == 40012) {
            if (!check("static_second_face_removed", loads.size() == 1 && loads[0]["faces"].size() == 1 &&
                       loads[0]["faces"][0]["_pick"] == I.faceSelector, persisted)) return;
            if (!siSeek("Pressure", p)) return;
            siGesture(p, p, false, "Switch to the Pressure tool");
        } else if (I.step == 40014) {
            if (!check("static_pressure_tool_applies", loads.size() == 2 && loads[1]["type"] == "pressure" &&
                       loads[1]["faces"].size() == 1 && loads[1]["faces"][0]["_pick"] == second, persisted)) return;
            if (!siSeek("Roller", p)) return;
            siGesture(p, p, false, "Switch to the Roller tool");
        } else {
            const auto fixtures = persisted.value("fixtures", nlohmann::json::array());
            if (!check("static_roller_holds_one_axis", fixtures.size() == 1 &&
                       fixtures[0]["_pick"] == second && fixtures[0]["dofs"].size() == 1, persisted)) return;
            I.fidelityCase = 0;
        }
        siNext(); break;
    }
    case 40013:
    case 40015:
        siGesture(I.facePoint, I.facePoint, false, "Click a face with the new tool");
        siNext(); break;
    case 40017:
        if (I.fidelityCase == static_cast<int>(std::size(kSiToolShots))) {
            I.fidelityCase = 0;
            I.study = st.simManager->activeStudyId();
            st.simManager->handleCommand(st, "sim_new_static");
            siGo(30001); break;
        }
        I.study = st.simManager->activeStudyId();
        st.simManager->handleCommand(st, kSiToolShots[I.fidelityCase].command);
        siNext(); break;
    case 40018: {
        // The last edit may still be refreshing the study list, which refuses a new study.
        if (st.simManager->activeStudyId() == I.study) { --I.step; return; }
        const SiToolShot& shot = kSiToolShots[I.fidelityCase];
        if (std::strcmp(shot.command, "sim_new_flow") == 0) st.simManager->handleCommand(st, "sim_flow_bc");
        if (std::strcmp(shot.command, "sim_new_topology") == 0) st.simManager->handleCommand(st, "sim_load_force");
        if (shot.tool) {
            if (!siSeek(shot.tool, p) || !siFacePoint(st)) return;
            siGesture(p, p, false, shot.name);
        }
        siNext(); break;
    }
    case 40019:
        if (kSiToolShots[I.fidelityCase].tool) {
            if (!check("tool_active_on_study", st.simManager->wantsViewportFacePick(st),
                       kSiToolShots[I.fidelityCase].name)) return;
            siGesture(I.facePoint, I.facePoint, false, "Apply the tool to a face");
        }
        siNext(); break;
    case 40020:
        if (kSiToolShots[I.fidelityCase].tool && std::strcmp(kSiToolShots[I.fidelityCase].tool, "Mass") == 0) {
            nlohmann::json persisted;
            if (!siStudy(st, I.doc, st.simManager->activeStudyId(), persisted)) return;
            const auto masses = persisted.value("masses", nlohmann::json::array());
            if (!check("mass_tool_applies", masses.size() == 1 && masses[0].value("mass_g", 0.0) > 0.0 &&
                       masses[0]["faces"].size() == 1 && masses[0]["faces"][0]["_pick"] ==
                           nlohmann::json({{"body", I.face.body_id}, {"topo", I.face.topo_id}}) &&
                       persisted.value("loads", nlohmann::json::array()).empty(), persisted)) return;
        }
        I.capture = I.dir + "/" + kSiToolShots[I.fidelityCase].name + ".png";
        ++I.fidelityCase;
        siGo(40017); break;
    case 30001:
        // Creating a study is asynchronous and refused while the study list refreshes.
        if (st.rpc.interactionBusy()) return;
        if (st.simManager->activeStudyId() == I.study) {
            st.simManager->handleCommand(st, "sim_new_static");
            return;
        }
        I.study = st.simManager->activeStudyId();
        st.simManager->configureActive(st, 0.25f, "steel_1018");
        st.selection.clear();
        st.simManager->handleCommand(st, "sim_fixture");
        siGo(2); break;
    case 2:
        if (st.simManager->wantsViewportFacePick(st)) {
            if (!siSeek("Picking\xe2\x80\xa6", p)) return;
            siGesture(p, p, false, "Stop armed click picking before testing face drop");
            return;
        }
        if (st.rpc.interactionBusy()) return;   // a press on the model orbits until the edit settles
        if (!siSeek("Drop faces here", q) || !siFacePoint(st)) return;
        if (!I.report.contains("pick_after_study_edit")) {
            // The new study's material edit is still reloading the model.
            if (st.committedMeshRevision != st.docMirror.revision()) return;
            // Another client saves the study, so the app picks at a revision the engine has left.
            nlohmann::json study, saved;
            std::string error;
            if (!siStudy(st, I.doc, I.study, study)) return;
            study["metadata"]["other_client"] = "saved";
            const auto shown = st.docMirror.revision();
            const bool written = st.worker.call("sim_study_edit",
                {{"doc_id", I.doc}, {"study_id", I.study}, {"study", study}}, saved, error, 15000) &&
                !saved.contains("code");
            const auto selector = nlohmann::json::parse(st.docMirror.resolvePick(st.worker, I.face.body_id,
                "face", I.face.topo_id, error, true), nullptr, false);
            auto& evidence = I.report["pick_after_study_edit"];
            evidence = {{"shown_revision", shown}, {"saved_revision", saved.value("revision", 0)},
                        {"revision", st.docMirror.revision()}, {"mesh_revision", st.committedMeshRevision},
                        {"error", error}};
            if (!check("face_pick_survives_study_edit_elsewhere", written && error.empty() &&
                       saved.value("revision", 0) > static_cast<int>(shown) &&
                       ui::sim::validFace(selector, I.face.body_id, I.face.topo_id) &&
                       st.committedMeshRevision == st.docMirror.revision(), evidence)) return;
            return;   // the study list refreshes before the drag starts
        }
        siGesture(I.facePoint, q, true, "Drag rendered face to fixture well");
        siNext(); break;
    case 3: {
        if (!siSeek("Face 1", p)) return;
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        const auto fixtures = persisted.value("fixtures", nlohmann::json::array());
        if (!check("face_drop_persisted", fixtures.size() == 1 &&
                   fixtures[0].value("_pick", nlohmann::json()) ==
                       nlohmann::json({{"body", I.face.body_id}, {"topo", I.face.topo_id}}), persisted)) return;
        I.before = persisted;
        I.faceSelector = fixtures[0];
        if (!siDragItems("Face 1", "Drop faces here", "Copy fixture face chip back to its well")) return;
        siNext(); break;
    }
    case 4: {
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        if (!check("duplicate_safe_copy", persisted.value("fixtures", nlohmann::json::array()) ==
                   I.before["fixtures"], persisted["fixtures"])) return;
        // An agent leaves a note in the study before the person goes on.
        auto noted = st.simManager->activeStudyDefinition();
        noted["metadata"]["siminteractive"] = {{"owner", "agent"}, {"note", "from-agent"}};
        std::string error;
        if (!st.simManager->configureActiveStudy(st, noted, error)) { siFail("agent_note", error); return; }
        st.simManager->handleCommand(st, "sim_parameters");
        siNext(); break;
    }
    case 5:
        if (!siSeek("Force", p)) return;
        siGesture(p, I.facePoint, true, "Drag force setup tool onto rendered face");
        siNext(); break;
    case 6: {
        if (ui::setupDropPending() || st.rpc.interactionBusy()) return;
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        const auto loads = persisted.value("loads", nlohmann::json::array());
        if (!check("palette_face_load_persisted", loads.size() == 1 &&
                   loads[0].value("type", std::string()) == "force" &&
                   loads[0].value("faces", nlohmann::json::array()).size() == 1 &&
                   loads[0]["faces"][0].value("_pick", nlohmann::json()) ==
                       nlohmann::json({{"body", I.face.body_id}, {"topo", I.face.topo_id}}), persisted)) return;
        I.before = st.simManager->activeStudyDefinition();
        st.simManager->handleCommand(st, "sim_parameters");
        I.capture = I.dir + "/01_face_and_palette.png";
        siGo(60); break;
    }
    case 7:
        if (siSetting("/bond_gap_mm", "-1")) siNext();
        break;
    case 8: {
        // The native check behind the form refuses what no control can enter.
        auto wrong = I.before;
        wrong["mesh_order"] = 0;
        std::string error;
        const bool refused = !st.simManager->configureActiveStudy(st, wrong, error);
        if (!check("invalid_edit_reports_native_schema_error",
                   refused && error == "/mesh_order must be 1 or 2.", error)) return;
        siNext(); break;
    }
    case 9: {
        const char* reason = "Must be at least 0 mm.";
        if (!siSeek(reason, p)) return;
        if (!check("invalid_edit_reports_reason_at_field", shotItem(reason) != nullptr,
                   ui::audit::observedItems())) return;
        if (!check("invalid_edit_is_atomic", st.simManager->activeStudyDefinition() == I.before,
                   st.simManager->activeStudyDefinition())) return;
        I.capture = I.dir + "/02_refused_setting.png";
        I.edited = I.before;
        I.edited["mesh_order"] = 1;
        I.edited["mesh_fineness"] = 0.25;
        I.edited["bond_gap_mm"] = 0.25;
        I.edited["loads"][0]["vec"] = {0.0, 0.0, -321.0};
        I.edited["metadata"]["siminteractive"]["note"] = "retained-not-executed";
        siNext(); break;
    }
    case 10:
        if (siSetting("/bond_gap_mm", "0.25")) siNext();
        break;
    case 11:
        if (siSetting("/metadata/siminteractive/note", "retained-not-executed")) siGo(110);
        break;
    case 110:
        st.simManager->handleCommand(st, "sim_mesh");
        siNext(); break;
    case 111:
        if (!siSeek("Linear", p)) return;
        siGesture(p, p, false, "Choose linear elements on the Mesh page");
        siNext(); break;
    case 112:
        st.selection.clear();
        st.simManager->handleCommand(st, "sim_fixture");
        siNext(); break;
    case 113:
        if (I.textPhase == 0 && !siField("f", p, "##c", 2)) return;
        if (siType("-321", p, true, "Type the Z force on the load card")) siNext();
        break;
    case 114:
        st.simManager->handleCommand(st, "sim_parameters");
        siGo(12); break;
    case 12: {
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        // Page fields save in the background.
        if (persisted["loads"][0]["vec"] != I.edited["loads"][0]["vec"] &&
            pipingNow() - I.stepStarted < 20.0) return;
        if (!check("valid_edit_native_store", persisted.value("mesh_order", 0) == 1 &&
                   std::abs(persisted.value("mesh_fineness", 0.0) - 0.25) < 1e-6 &&
                   persisted["loads"][0]["vec"] == I.edited["loads"][0]["vec"] &&
                   persisted.value("bond_gap_mm", 0.0) == 0.25 &&
                   persisted.value("metadata", nlohmann::json()) == I.edited["metadata"] &&
                   persisted["fixtures"] == I.before["fixtures"] &&
                   persisted["id"] == I.before["id"] && persisted["type"] == I.before["type"], persisted)) return;
        I.edited = persisted;
        I.capture = I.dir + "/02_native_parameters.png";
        std::string err;
        if (!st.docMirror.save(st.worker, I.dir + "/interactive.step+", err)) { siFail("save", err); return; }
        nlohmann::json reopened;
        if (!st.worker.call("doc_open", {{"path", I.dir + "/interactive.step+"}}, reopened, err) ||
            reopened.contains("code")) { siFail("reopen", err.empty() ? reopened.dump() : err); return; }
        const std::string did = reopened.value("doc_id", std::string());
        nlohmann::json roundtrip, closed;
        const bool read = siStudy(st, did, I.study, roundtrip);
        st.worker.call("doc_close", {{"doc_id", did}}, closed, err);
        if (!read) return;
        if (!check("save_reopen_native_values", roundtrip["fixtures"] == persisted["fixtures"] &&
                   roundtrip["loads"] == persisted["loads"] && roundtrip["metadata"] == persisted["metadata"] &&
                   roundtrip["mesh_order"] == persisted["mesh_order"], roundtrip)) return;
        I.fidelityBase = persisted;
        siGo(100); break;
    }
    case 60:
        if (siFocusDraft("/metadata/siminteractive/note")) siNext();
        break;
    case 61: {
        std::string shown;
        if (!siReadText(shown, "/metadata/siminteractive/note")) return;
        if (!check("pristine_draft_reload_after_gesture",
                   shown == I.before["metadata"]["siminteractive"]["note"].get<std::string>(),
                   {{"rendered_field", shown}, {"native_setup", I.before}})) return;
        siGo(7); break;
    }
    case 100:
        if (siSetting("/bond_gap_mm", "-5")) siNext();
        break;
    case 101:
        if (!siSeek("Pressure", p)) return;
        siGesture(p, I.facePoint, true, "Add a distinct pressure boundary while a genuinely edited native draft is open");
        siNext(); break;
    case 102: {
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        if (!check("dirty_conflict_has_actual_native_edit",
                   persisted["loads"].size() == I.fidelityBase["loads"].size() + 1, persisted)) return;
        I.before = st.simManager->activeStudyDefinition();
        if (siFocusDraft("/bond_gap_mm")) siNext();
        break;
    }
    case 103: {
        std::string draft;
        if (!siReadText(draft, "/bond_gap_mm")) return;
        if (!check("dirty_draft_preserved_after_gesture", draft == "-5",
                   {{"rendered_draft", draft}, {"native_setup", I.before}})) return;
        // An agent changes the very setting the refused entry is about.
        auto changed = I.before;
        changed["bond_gap_mm"] = 0.4;
        std::string error;
        if (!st.simManager->configureActiveStudy(st, changed, error)) return; // engine still busy
        I.before = st.simManager->activeStudyDefinition();
        siGo(130); break;
    }
    case 130:
        if (siSetting("/bond_gap_mm", "0.6")) siGo(104);
        break;
    case 104: {
        const char* conflict = "This changed to 0.4 while you were editing it. Undo your edit to see it.";
        if (!siSeek(conflict, p)) return;
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        if (!check("dirty_draft_stale_apply_refused", shotItem(conflict) != nullptr &&
                   st.simManager->activeStudyDefinition() == I.before &&
                   persisted["loads"] == I.before["loads"] && persisted["bond_gap_mm"] == 0.4,
                   {{"native_setup", persisted}, {"rendered_items", ui::audit::observedItems()}})) return;
        if (siFocusDraft("/bond_gap_mm")) siNext();
        break;
    }
    case 105: {
        std::string draft;
        if (!siReadText(draft, "/bond_gap_mm")) return;
        if (!check("dirty_draft_preserved_after_refusal", draft == "0.6", draft)) return;
        if (!siSeek("Undo edit", p)) return;
        siGesture(p, p, false, "Explicitly go back to the stored value after the refusal");
        siNext(); break;
    }
    case 106:
        if (siFocusDraft("/bond_gap_mm")) siNext();
        break;
    case 107: {
        std::string draft;
        if (!siReadText(draft, "/bond_gap_mm")) return;
        if (!check("dirty_draft_revert_reloads_current", draft == "0.4", draft)) return;
        I.fidelityCase = 0;
        siGo(120); break;
    }
    case 120:
        if (I.fidelityCase == 1) {
            st.simManager->handleCommand(st, "sim_new_fatigue");
            siGo(30002); break;
        }
        [[fallthrough]];
    case 30002: {
        if (I.fidelityCase == 1) I.study = st.simManager->activeStudyId();
        I.before = st.simManager->activeStudyDefinition();
        I.edited = I.before;
        if (I.fidelityCase == 0) I.edited["material"] = "alu_6061";
        else {
            const char* tokens[] = {"reversed", "zero_based", "ratio", "ratio"};
            I.edited["fatigue"] = {{"load_type", tokens[I.fidelityCase - 1]}};
            if (I.fidelityCase >= 3)
                I.edited["fatigue"]["load_ratio"] = I.fidelityCase == 3 ? 0.2 : -0.4;
        }
        if (I.fidelityCase == 0) {
            st.simManager->handleCommand(st, "sim_material");
            siGo(121); break;
        }
        // The agent's spectrum token goes through the native check; the person then edits
        // another setting, which must leave the token as it was written.
        I.edited["max_size_mm"] = 9.0;
        std::string error;
        auto authored = I.edited;
        authored.erase("max_size_mm");
        if (!st.simManager->configureActiveStudy(st, authored, error)) {
            if (pipingNow() - I.stepStarted > 20.0) siFail("fatigue_token", error);
            return;
        }
        st.simManager->handleCommand(st, "sim_parameters");
        siGo(122); break;
    }
    case 121: {
        std::string error;
        if (!st.simManager->configureActiveStudy(st, I.edited, error)) {
            if (pipingNow() - I.stepStarted > 20.0) siFail("library_material", error);
            return;
        }
        siGo(123); break;
    }
    case 131: {
        // A person starts from the library material and changes it for this study only.
        if (!siSeek("Change values for this study", p)) return;
        siGesture(p, p, false, "Change the material's values for this study");
        siNext(); break;
    }
    case 132: {
        const auto material = st.simManager->activeStudyDefinition().value("material", nlohmann::json());
        if (material.is_string() && pipingNow() - I.stepStarted < 20.0) return;
        if (!check("study_material_keeps_library_values", material.is_object() &&
                   material.value("E_mpa", 0.0) > 0.0 && material.value("nu", 0.0) > 0.0 &&
                   st.docMirror.tree().value("material", nlohmann::json::object()).value("key", std::string()) == "alu_6061",
                   material)) return;
        siNext(); break;
    }
    case 133:
        if (siSetting("/material/yield_mpa", "123.5")) siNext();
        break;
    case 134: {
        const auto material = st.simManager->activeStudyDefinition().value("material", nlohmann::json::object());
        if (material.value("yield_mpa", 0.0) != 123.5 && pipingNow() - I.stepStarted < 20.0) return;
        if (!check("study_material_value_edited", material.value("yield_mpa", 0.0) == 123.5, material)) return;
        I.capture = I.dir + "/03_study_material.png";
        I.fidelityCase = 1;
        siGo(120); break;
    }
    case 122:
        if (siSetting("/max_size_mm", "9")) siNext();
        break;
    case 123: {
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        if (I.fidelityCase == 0) {
            if (!check("library_material_string_updates_document_and_setup",
                       st.docMirror.tree().value("material", nlohmann::json::object()).value("key", std::string()) == "alu_6061" &&
                       persisted.value("material", nlohmann::json()) == "alu_6061" &&
                       st.simManager->activeStudyDefinition().value("material", nlohmann::json()) == "alu_6061",
                       {{"document_material", st.docMirror.tree().value("material", nlohmann::json())},
                        {"native_setup", persisted}})) return;
            siGo(131); break;
        } else {
            const auto spectrum = persisted.value("fatigue", nlohmann::json::object());
            if (persisted.value("max_size_mm", 0.0) != 9.0) { siFail("fatigue_edit", persisted.dump()); return; }
            if (!check("fatigue_native_token_accepted_without_cycle_override", spectrum == I.edited["fatigue"] &&
                       !spectrum.contains("lmin") && !spectrum.contains("lmax"), persisted)) return;
            std::string err;
            const std::string path = I.dir + "/fatigue_" + std::to_string(I.fidelityCase) + ".step+";
            if (!st.docMirror.save(st.worker, path, err)) { siFail("fatigue_save", err); return; }
            nlohmann::json opened, roundtrip, closed;
            if (!st.worker.call("doc_open", {{"path", path}}, opened, err) || opened.contains("code")) {
                siFail("fatigue_reopen", err.empty() ? opened.dump() : err); return;
            }
            const std::string did = opened.value("doc_id", std::string());
            const bool read = siStudy(st, did, I.study, roundtrip);
            st.worker.call("doc_close", {{"doc_id", did}}, closed, err);
            if (!read || !check("fatigue_native_token_reopened_without_cycle_override",
                               roundtrip.value("fatigue", nlohmann::json()) == spectrum, roundtrip)) return;
        }
        if (++I.fidelityCase < 5) siGo(120);
        else {
            st.simManager->handleCommand(st, "sim_new_static");
            siGo(30003);
        }
        break;
    }
    case 30003: {
        I.study = st.simManager->activeStudyId();
        I.before = st.simManager->activeStudyDefinition();
        I.edited = I.before;
        I.edited.erase("order");
        I.edited["mesh_order"] = 1;
        std::string error;
        if (!st.simManager->configureActiveStudy(st, I.edited, error)) { siFail("alias_baseline", error); return; }
        I.before = st.simManager->activeStudyDefinition();
        I.edited = I.before;
        I.edited["mesh_order"] = 2;
        I.edited["order"] = 1;
        const bool refused = !st.simManager->configureActiveStudy(st, I.edited, error);
        if (!check("mesh_alias_conflict_reports_actual_error", refused &&
                   error == "The element order was given twice with different values. Choose it once." &&
                   st.simManager->activeStudyDefinition() == I.before, error)) return;
        I.fidelityCase = 0;
        siGo(140); break;
    }
    case 140: {
        // Eight additional real FEA solves: sampled modal reference, prose/object/SID modal
        // reruns, prose/object/terminal-compound static reruns and nondefault-ambient thermal.
        // Query fixture authoring is canonical; the mesh and ambient edits still use the real fields and Run.
        const bool modal = I.fidelityCase <= 2 || I.fidelityCase == 5, thermal = I.fidelityCase == 7;
        if (I.fidelityCase == 0) {
            nlohmann::json queried, sampled;
            std::string error;
            if (!st.worker.call("doc_query", {{"doc_id", I.doc},
                       {"query", {{"of", "face"}, {"side", "left"}}}}, queried, error) ||
                queried.contains("code") || queried.value("matches", nlohmann::json::array()).size() != 1) {
                siFail("modal_reference_face_query", error.empty() ? queried.dump() : error); return;
            }
            if (!st.worker.call("doc_face_points", {{"doc_id", I.doc}, {"selector", queried["matches"][0]}},
                                sampled, error) || sampled.contains("code") ||
                sampled.value("points", nlohmann::json::array()).empty()) {
                siFail("modal_reference_sampling", error.empty() ? sampled.dump() : error); return;
            }
            I.terminalFixture = sampled;
            I.report["modal_reference_boundary"] = {{"query_matches", queried}, {"sampled_faceset", sampled}};
            I.fixtureSid = queried["matches"][0].value("sid", std::string());
            if (I.fixtureSid.empty()) { siFail("modal_reference_stable_sid", queried.dump()); return; }
            if (!st.worker.call("doc_query", {{"doc_id", I.doc},
                    {"query", {{"of", "face"}, {"side", "right"}}}}, queried, error) ||
                queried.contains("code") || queried.value("matches", nlohmann::json::array()).size() != 1 ||
                !st.worker.call("doc_face_points", {{"doc_id", I.doc}, {"selector", queried["matches"][0]}},
                                sampled, error) || sampled.contains("code") ||
                sampled.value("points", nlohmann::json::array()).empty()) {
                siFail("compound_reference_load_sampling", error.empty() ? queried.dump() : error); return;
            }
            I.terminalLoad = sampled;
            I.report["static_reference_load_boundary"] = {{"query_matches", queried}, {"sampled_faceset", sampled}};
        }
        st.simManager->handleCommand(st, thermal ? "sim_new_thermal_fea" :
                                            modal ? "sim_new_modal" : "sim_new_static");
        siGo(30009); break;
    }
    case 30009: {
        const bool modal = I.fidelityCase <= 2 || I.fidelityCase == 5, thermal = I.fidelityCase == 7;
        I.study = st.simManager->activeStudyId();
        I.edited = st.simManager->activeStudyDefinition();
        I.edited["mesh_order"] = modal ? 2 : 1;
        I.edited["order"] = modal ? 2 : 1;
        I.edited["fineness"] = 0.2;
        I.edited["learned_advisor"] = false;
        I.edited["material"] = thermal ?
            nlohmann::json{{"k_w_mk", 160.0}, {"cp_j_kgk", 900.0}, {"density_g_cm3", 2.7}} :
            nlohmann::json{{"E_mpa", 210000.0}, {"nu", 0.3}, {"density_g_cm3", 7.85}, {"yield_mpa", 250.0}};
        nlohmann::json fixture;
        if (I.fidelityCase == 0) fixture = I.terminalFixture;
        else if (I.fidelityCase == 5) fixture = {{"face", I.fixtureSid}};
        else if (I.fidelityCase == 6) fixture = {{"facesets", {I.terminalFixture, I.terminalFixture}}};
        else if (I.fidelityCase == 2 || I.fidelityCase == 4)
            fixture = {{"face", {{"of", "face"}, {"side", "left"}}}};
        else fixture = {{"face", "left"}};
        if (thermal) fixture["temp_c"] = 20.0;
        I.edited["fixtures"] = nlohmann::json::array({fixture});
        I.edited["loads"] = nlohmann::json::array();
        if (!modal) {
            const nlohmann::json face = I.fidelityCase == 4 ?
                nlohmann::json{{"of", "face"}, {"side", "right"}} : nlohmann::json("right");
            I.edited["loads"].push_back(thermal ?
                nlohmann::json{{"type", "convection"}, {"face", face}, {"h", 10.0}, {"ambient_c", 50.0}} :
                nlohmann::json{{"type", "force"}, {"face", face}, {"force", {0.0, 0.0, -100.0}}});
            if (I.fidelityCase == 6)
                I.edited["loads"] = nlohmann::json::array({{{"type", "force"},
                    {"faces", nlohmann::json::array({{{"facesets", {I.terminalLoad, I.terminalLoad}}}})},
                    {"force", {0.0, 0.0, -100.0}}}});
        }
        if (thermal) I.edited.erase("transient");
        else I.edited["n_modes"] = 3;
        std::string error;
        if (!st.simManager->configureActiveStudy(st, I.edited, error)) {
            siFail("native_boundary_fixture", error); return;
        }
        if (I.fidelityCase == 0) {
            const auto before = st.simManager->activeStudyDefinition();
            auto blocked = before;
            blocked["mesh_order"] = 1; blocked["order"] = 1;
            st.rpc.call("doc_tree", {{"doc_id", I.doc}}, [](const core::RpcResult& r) {
                g_si.report["document_read_probe_completed"] = r.ok;
            });
            const bool refused = !st.simManager->configureActiveStudy(st, blocked, error);
            nlohmann::json persisted;
            if (!siStudy(st, I.doc, I.study, persisted)) return;
            if (!check("document_request_blocks_setup_edit_atomically",
                       refused && st.simManager->activeStudyDefinition() == before &&
                       persisted.value("mesh_order", 0) == before.value("mesh_order", 0) &&
                       persisted.value("order", 0) == before.value("order", 0), persisted)) return;
        }
        I.edited = st.simManager->activeStudyDefinition();
        // Deliberately change just one of an already-retained pair. Apply must synchronize
        // the other name, and the real solver's mesh_quality.order must agree, not just JSON.
        if (!thermal) {
            if (I.fidelityCase == 1 || I.fidelityCase == 3) {
                I.edited["order"] = modal ? 1 : 2; // an agent that only knows the other name
                if (!st.simManager->configureActiveStudy(st, I.edited, error)) {
                    siFail("native_order_alias", error); return;
                }
            }
            I.edited["mesh_order"] = I.edited["order"] = modal ? 1 : 2;
        } else {
            // The solver's own name for it is kept in step with the one the agent used.
            I.edited["loads"][0]["ambient_c"] = I.edited["loads"][0]["t_amb_c"] = 75.0;
        }
        st.selection.clear();
        st.simManager->handleCommand(st, thermal ? "sim_fixture" : "sim_mesh");
        siGo(I.fidelityCase == 1 || I.fidelityCase == 3 ? 143 : 141); break;
    }
    case 141: {
        const bool modal = I.fidelityCase <= 2 || I.fidelityCase == 5;
        if (I.fidelityCase == 7) {
            if (I.textPhase == 0 && !siField("tamb", p)) return;
            if (siType("75", p, true, "Type the ambient temperature on the load card")) siGo(143);
            break;
        }
        if (!siSeek(modal ? "Linear" : "Quadratic", p)) return;
        siGesture(p, p, false, "Choose the element order on the Mesh page");
        I.metadataDuringApply = I.fidelityCase == 0;
        siGo(143); break;
    }
    case 143: {
        const auto definition = st.simManager->activeStudyDefinition();
        const bool applied = definition["fixtures"] == I.edited["fixtures"] &&
            definition["loads"] == I.edited["loads"] &&
            (I.fidelityCase == 7 ||
             (definition.value("mesh_order", 0) == (I.fidelityCase <= 2 || I.fidelityCase == 5 ? 1 : 2) &&
              definition.value("order", 0) == (I.fidelityCase <= 2 || I.fidelityCase == 5 ? 1 : 2)));
        if (I.fidelityCase == 0 &&
            !check("global_metadata_poll_does_not_cancel_native_apply",
                   I.metadataQueued && applied, definition)) return;
        auto expected = I.edited, kept = definition;
        for (auto* record : {&expected, &kept})
            for (const char* key : {"result_summary", "loads"}) record->erase(key);
        // Everything the edit did not touch is exactly as the agent wrote it.
        if (!check("query_rerun_rendered_draft_matches_authored", kept == expected,
                   {{"case", I.fidelityCase}, {"definition", definition}, {"authored", I.edited}})) return;
        if (!check("query_rerun_native_editor_applied", applied,
                   {{"case", I.fidelityCase}, {"definition", definition}, {"authored", I.edited},
                    {"observed_items", ui::audit::observedItems()}})) return;
        const char* run = I.fidelityCase <= 2 || I.fidelityCase == 5 ? "Run Modal" :
                          I.fidelityCase == 7 ? "Run Thermal FEA" : "Run Static";
        if (!siSeek(run, p)) return;
        siGesture(p, p, false, "Run actual native solver from observed GUI footer with authored boundaries");
        siNext(); break;
    }
    case 144: {
        if (st.simManager->runUi().running || !st.simClient) return;
        // Structural results are projected into Study fields rather than advResult. Observe
        // the shared native completion verbatim, but only once THIS study has its own result.
        if (st.simManager->activeStudyDefinition().value("result_summary", std::string()).empty()) return;
        nlohmann::json result;
        {
            auto& job = st.simClient->job();
            std::lock_guard<std::mutex> lock(job.mtx);
            const char* expected = I.fidelityCase <= 2 || I.fidelityCase == 5 ? "sim_run_modal" :
                                   I.fidelityCase == 7 ? "sim_run_thermal" : "sim_run_static";
            if (job.ownerDocId != I.doc || job.method != expected) return;
            if (!job.ok) { siFail("fidelity_solver_refused", job.error); return; }
            result = job.result;
        }
        if (!result.is_object() || result.empty()) return;
        if (!check("fidelity_rerun_native_result_ok", result.value("ok", false) &&
                   result.value("mesh_quality", nlohmann::json::object()).value("n_elems", 0) > 0, result)) return;
        if (I.fidelityCase <= 2 || I.fidelityCase == 5) {
            const auto freqs = result.value("freqs_hz", nlohmann::json::array());
            bool finite = freqs.size() >= 3;
            for (const auto& f : freqs) finite &= f.is_number() && std::isfinite(f.get<double>()) && f.get<double>() > 1.0;
            if (!check("modal_fixture_resolves_positive_native_modes", finite, result)) return;
            if (I.fidelityCase == 0) I.modalReference = result;
            else {
                const auto reference = I.modalReference.value("freqs_hz", nlohmann::json::array());
                bool equal = reference.size() == freqs.size();
                if (equal) for (size_t k = 0; k < freqs.size(); ++k)
                    equal &= std::abs(freqs[k].get<double>() - reference[k].get<double>()) <=
                             std::max(1e-5, std::abs(reference[k].get<double>()) * 1e-6);
                if (!check(I.fidelityCase == 1 ? "modal_free_text_query_matches_sampled_boundary_solver" :
                           I.fidelityCase == 5 ? "modal_stable_sid_query_matches_sampled_boundary_solver" :
                                                "modal_structured_query_matches_sampled_boundary_solver",
                           equal, {{"reference_native_result", I.modalReference}, {"query_native_result", result},
                                   {"sampled_reference_boundary", I.terminalFixture}})) return;
            }
        } else if (I.fidelityCase < 7) {
            const auto reactions = result.value("reactions", nlohmann::json::object());
            const auto applied = reactions.value("applied_force_n", nlohmann::json::array());
            const auto reaction = reactions.value("reaction_force_n", nlohmann::json::array());
            const double displacement = result.value("summary", nlohmann::json::object()).value("max_disp_mm", 0.0);
            const bool balanced = applied.size() == 3 && reaction.size() == 3 &&
                std::abs(applied[0].get<double>()) < 1e-6 && std::abs(applied[1].get<double>()) < 1e-6 &&
                std::abs(applied[2].get<double>() + 100.0) < 1e-5 &&
                std::abs(reaction[2].get<double>() - 100.0) < 0.1 &&
                reactions.value("equilibrium_error_pct", 100.0) < 0.1 &&
                std::isfinite(displacement) && displacement > 0.0;
            if (!check(I.fidelityCase == 3 ? "static_free_text_fixture_load_queries_execute" :
                       I.fidelityCase == 6 ? "static_terminal_compound_fixture_load_executes_one_resultant" :
                                            "static_structured_fixture_load_queries_execute", balanced, result)) return;
            if (I.fidelityCase == 4) {
                I.staticReference = result;
                I.staticSetup = st.simManager->activeStudyDefinition();
            }
            if (I.fidelityCase == 6) {
                const double reference = I.staticReference["summary"].value("max_disp_mm", 0.0);
                if (!check("static_compound_duplicate_leaves_match_native_reference_solution",
                           reference > 0.0 && std::abs(displacement - reference) < std::max(1e-6, reference * 1e-5),
                           {{"reference_native_result", I.staticReference}, {"compound_native_result", result}})) return;
            }
        } else {
            bool ambientResolved = false;
            for (const auto& boundary : result.value("flux_summary", nlohmann::json::array()))
                ambientResolved |= boundary.value("type", std::string()) == "convection" &&
                    boundary.value("n_nodes", 0) > 0 &&
                    std::abs(boundary.value("t_amb_c", 0.0) - 75.0) < 1e-8 &&
                    std::abs(boundary.value("h_w_m2k", 0.0) - 10.0) < 1e-8;
            const auto summary = result.value("summary", nlohmann::json::object());
            // A nonzero film/fixture temperature difference is required by the
            // native steady solver. Check the exact insulated 1-D slab solution,
            // which also detects loss of the authored conductivity or ambient.
            const double expectedMax = (160.0 / 0.06 * 20.0 + 10.0 * 75.0) /
                                       (160.0 / 0.06 + 10.0);
            if (!check("thermal_ambient_alias_native_boundary_and_slab_solution", ambientResolved &&
                       !result.value("transient", false) &&
                       std::abs(summary.value("max_temp_c", 0.0) - expectedMax) < 1e-3 &&
                       std::abs(summary.value("min_temp_c", 0.0) - 20.0) < 1e-3, result)) return;
        }
        if (I.fidelityCase < 7 &&
            !check("edited_mesh_aliases_match_actual_native_element_order",
                   result["mesh_quality"].value("order", 0) == (I.fidelityCase <= 2 || I.fidelityCase == 5 ? 1 : 2),
                   {{"native_setup", st.simManager->activeStudyDefinition()}, {"native_result", result}})) return;
        I.report["native_fidelity_runs"].push_back({{"case", I.fidelityCase},
            {"definition", st.simManager->activeStudyDefinition()}, {"native_result", result}});
        I.capture = I.dir + "/fidelity_" + std::to_string(I.fidelityCase) + "_native_result.png";
        if (++I.fidelityCase < 8) {
            I.afterCapture = [](AppState&) { siGo(140); };
        } else {
            I.afterCapture = [](AppState&) { g_si.fidelityCase = 0; siGo(150); };
        }
        break;
    }
    case 150:
        st.simManager->handleCommand(st, "sim_new_static");
        siGo(30004); break;
    case 30004:
        I.study = st.simManager->activeStudyId();
        I.edited = st.simManager->activeStudyDefinition();
        I.edited["material"] = I.staticSetup["material"];
        I.edited["mesh_order"] = 2;
        I.edited["order"] = 2;
        I.edited["fineness"] = 0.2;
        I.edited["fixtures"] = nlohmann::json::array({I.terminalFixture});
        I.edited["loads"] = nlohmann::json::array({{{"type", "force"},
            {"faces", nlohmann::json::array({I.terminalLoad})}, {"force", {0.0, 0.0, -100.0}}}});
        if (I.fidelityCase == 0)
            I.edited["fixtures"] = nlohmann::json::array({{{"facesets", nlohmann::json::array()}}});
        else if (I.fidelityCase == 1)
            I.edited["fixtures"] = nlohmann::json::array({{{"facesets",
                nlohmann::json::array({{{"facesets", nlohmann::json::array({I.terminalFixture})}}})}}});
        else
            I.edited["loads"][0]["faces"] = nlohmann::json::array({{{"facesets", {I.terminalLoad}}, {"tol_mm", 1.0}}});
        siGo(152); break;
    case 152: {
        // Only an agent can write such a boundary; the pane must still refuse to run it.
        std::string error;
        if (!st.simManager->configureActiveStudy(st, I.edited, error)) {
            if (pipingNow() - I.stepStarted > 20.0) siFail("malformed_compound", error);
            return;
        }
        siNext(); break;
    }
    case 153: {
        const auto definition = st.simManager->activeStudyDefinition();
        if (!check("malformed_compound_native_editor_definition_applied",
                   definition["fixtures"] == I.edited["fixtures"] && definition["loads"] == I.edited["loads"],
                   definition)) return;
        nlohmann::json disabled;
        for (const auto& item : ui::audit::observedItems())
            if (shotLabel(item, "Run Static") && item.value("visible", false) && !item.value("enabled", true))
                disabled = item;
        if (!check("malformed_compound_real_rendered_run_disabled", disabled.is_object() &&
                   !disabled.empty() && !st.simManager->runUi().running,
                   {{"case", I.fidelityCase}, {"rendered_run_control", disabled},
                    {"rendered_items", ui::audit::observedItems()}, {"native_setup", definition}})) return;
        I.capture = I.dir + "/malformed_compound_" + std::to_string(I.fidelityCase) + "_run_disabled.png";
        if (++I.fidelityCase < 3) I.afterCapture = [](AppState&) { siGo(150); };
        else I.afterCapture = [](AppState& state) {
            state.simManager->handleCommand(state, "sim_hyd_new");
            state.ribbonTab = ui::kRibbonTabHydraulics;
            siGo(13);
        };
        break;
    }
    case 13: {
        auto& hp = st.simManager->hydraulic();
        if (!hp.circuit().is_object() || hp.circuit().value("components", nlohmann::json::array()).is_null()) return;
        if (!hp.lastError().empty()) { siFail("hydraulic_new", hp.lastError()); return; }
        if (!check("hydraulic_canvas_gestures_start_blank",
                   hp.circuit().value("components", nlohmann::json::array()).empty() &&
                   hp.circuit().value("hoses", nlohmann::json::array()).empty(), hp.circuit())) return;
        st.simManager->handleCommand(st, "sim_hyd_add");
        hp.setCentralView(ui::HydraulicPanel::CentralView::Schematic);
        siNext(); break;
    }
    case 14: {
        if (!siSeek("###hyd_canvas_palette_pump", p, "hyd_canvas_palette")) {
            if (pipingNow() - I.stepStarted > 10.0)
                siFail("hydraulic_canvas_pump_toolbar_missing", ui::audit::observedItems().dump());
            return;
        }
        bool palette = false;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("native_label", std::string()) == "###hyd_canvas_palette_pump" &&
                item.value("visible", false) && item.value("enabled", true)) {
                p = shotPoint(item); palette = true; break;
            }
        if (!check("hydraulic_canvas_pump_toolbar_source", palette, ui::audit::observedItems())) return;
        const auto pos = st.simManager->hydraulic().schematicScreenPosition(-80.0, 0.0);
        siGesture(p, ImVec2(pos.first, pos.second), true, "Drag Pump from the in-canvas ISO toolbar");
        siNext(); break;
    }
    case 15: {
        const auto& components = st.simManager->hydraulic().circuit().value("components", nlohmann::json::array());
        if (!check("hydraulic_palette_placement", components.size() == 1 &&
                   components[0].value("type", std::string()) == "pump" &&
                   placedAt(components[0], -80.0, 0.0), components)) return;
        I.pump = components[0].value("id", std::string());
        if (!siSeek("###hyd_canvas_palette_reservoir", p, "hyd_canvas_palette")) {
            if (pipingNow() - I.stepStarted > 10.0)
                siFail("hydraulic_canvas_reservoir_toolbar_missing", ui::audit::observedItems().dump());
            return;
        }
        bool palette = false;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("native_label", std::string()) == "###hyd_canvas_palette_reservoir" &&
                item.value("visible", false) && item.value("enabled", true)) {
                p = shotPoint(item); palette = true; break;
            }
        if (!check("hydraulic_canvas_reservoir_toolbar_source", palette, ui::audit::observedItems())) return;
        // The schematic fits the first component; keep the second drop inside that visible view.
        const auto pos = st.simManager->hydraulic().schematicScreenPosition(-20.0, 0.0);
        siGesture(p, ImVec2(pos.first, pos.second), true, "Drag Reservoir from the in-canvas ISO toolbar");
        siNext(); break;
    }
    case 16: {
        auto& hp = st.simManager->hydraulic();
        const auto components = hp.circuit().value("components", nlohmann::json::array());
        bool positioned = false;
        for (const auto& c : components)
            if (c.value("type", std::string()) == "reservoir") {
                I.tank = c.value("id", std::string());
                positioned = placedAt(c, -20.0, 0.0);
            }
        if (!check("hydraulic_second_placement", components.size() == 2 && positioned, components)) return;
        I.report["hydraulic_before_click_connection"] = hp.circuit();
        const auto pos = hp.portScreenPosition(I.pump, "T");
        siGesture(ImVec2(pos.first, pos.second), ImVec2(pos.first, pos.second), false, "Pick pump T port");
        siNext(); break;
    }
    case 17: {
        const auto& hp = st.simManager->hydraulic();
        if (!check("hydraulic_first_port_click_stages_without_hose",
                   hp.selectedComponentId() == I.pump &&
                   hp.circuit() == I.report["hydraulic_before_click_connection"],
                   {{"selected_component", hp.selectedComponentId()}, {"circuit", hp.circuit()}})) return;
        const auto pos = st.simManager->hydraulic().portScreenPosition(I.tank, "S");
        siGesture(ImVec2(pos.first, pos.second), ImVec2(pos.first, pos.second), false, "Pick reservoir suction port");
        siNext(); break;
    }
    case 18: {
        const auto hoses = st.simManager->hydraulic().circuit().value("hoses", nlohmann::json::array());
        const auto expected = nlohmann::json::array({
            {{"component_id", I.pump}, {"port", "T"}},
            {{"component_id", I.tank}, {"port", "S"}}});
        if (!check("hydraulic_second_port_click_connects", hoses.size() == 1 &&
                   hoses[0].value("connections", nlohmann::json::array()) == expected, hoses)) return;
        siNext(); break;
    }
    case 19: {
        auto& hp = st.simManager->hydraulic();
        const auto hoses = hp.circuit().value("hoses", nlohmann::json::array());
        const auto expectedEnds = nlohmann::json::array({
            {{"component_id", I.pump}, {"port", "T"}},
            {{"component_id", I.tank}, {"port", "S"}}});
        if (!check("hydraulic_port_connection", hoses.size() == 1 &&
                   hoses[0].value("connections", nlohmann::json::array()) == expectedEnds, hoses)) return;
        nlohmann::json stored;
        if (!siStudy(st, I.doc, hp.studyId(), stored)) return;
        if (!check("hydraulic_native_store", stored.at("params").at("circuit") == hp.circuit(), stored)) return;
        I.before = hp.circuit();
        nlohmann::json cad;
        std::string error;
        if (!st.worker.call("doc_tree", {{"doc_id", I.doc}}, cad, error, 15000) ||
            cad.contains("code") || !cad.contains("tree") || !cad["tree"].is_object() ||
            !cad.contains("revision") || !cad["revision"].is_number_integer()) {
            siFail("hydraulic_cad_history_baseline_read", error.empty() ? cad.dump() : error); return;
        }
        auto geometry = cad["tree"];
        geometry.erase("studies");
        I.report["hydraulic_keyboard_cad_baseline"] = {
            {"scope", "CAD geometry/features must remain unchanged; each native hydraulic study save advances the document revision and the mirror follows it."},
            {"doc_id", I.doc}, {"native_revision", cad["revision"]},
            {"mirror_revision", st.docMirror.revision()}, {"geometry", std::move(geometry)},
            {"mirror_features", st.docMirror.tree().value("features", nlohmann::json::array())}};
        I.report["hydraulic_connected_before_delete"] = I.before;
        const auto centre = hp.schematicScreenPosition(-80.0, 0.0);
        p = ImVec2(centre.first, centre.second);
        siGesture(p, p, false, "Select canvas pump before pressing Delete");
        siGo(300); break;
    }
    case 300: {
        auto& hp = st.simManager->hydraulic();
        if (!check("hydraulic_canvas_pump_selected_for_delete",
                   hp.selectedComponentId() == I.pump && hp.canUndo(),
                   {{"selected_component", hp.selectedComponentId()}, {"pump", I.pump},
                    {"can_undo", hp.canUndo()}})) return;
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(I.source.x, I.source.y);
        io.AddKeyEvent(ImGuiKey_Delete, true);
        I.report["actions"].push_back({{"action", "Delete the selected pump using the canvas keyboard"},
                                       {"key", "Delete"}, {"pointer", {I.source.x, I.source.y}}});
        siNext(); break;
    }
    case 301: {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(I.source.x, I.source.y);
        if (!ImGui::IsKeyDown(ImGuiKey_Delete)) return;
        io.AddKeyEvent(ImGuiKey_Delete, false);
        siNext(); break;
    }
    case 302: {
        if (ImGui::IsKeyDown(ImGuiKey_Delete)) return;
        auto& hp = st.simManager->hydraulic();
        const auto& circuit = hp.circuit();
        const auto components = circuit.value("components", nlohmann::json::array());
        const auto hoses = circuit.value("hoses", nlohmann::json::array());
        if (!check("hydraulic_canvas_delete_removes_component_and_dangling_hose",
                   components.size() == 1 && components[0].value("id", std::string()) == I.tank &&
                   hoses.empty(), circuit)) return;
        nlohmann::json stored;
        if (!siStudy(st, I.doc, hp.studyId(), stored)) return;
        if (!check("hydraulic_canvas_delete_persisted", stored.at("params").at("circuit") == circuit, stored)) return;
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(I.source.x, I.source.y);
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_Z, true);
        I.report["actions"].push_back({{"action", "Undo canvas Delete using Ctrl+Z"},
                                       {"key", "Ctrl+Z"}, {"pointer", {I.source.x, I.source.y}}});
        siNext(); break;
    }
    case 303: {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(I.source.x, I.source.y);
        if (!io.KeyCtrl || !ImGui::IsKeyDown(ImGuiKey_Z)) return;
        io.AddKeyEvent(ImGuiKey_Z, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        siNext(); break;
    }
    case 304: {
        if (ImGui::GetIO().KeyCtrl || ImGui::IsKeyDown(ImGuiKey_Z)) return;
        auto& hp = st.simManager->hydraulic();
        if (!check("hydraulic_canvas_ctrl_z_restores_exact_circuit", hp.circuit() == I.before,
                   {{"before_delete", I.before}, {"restored", hp.circuit()}})) return;
        nlohmann::json stored;
        if (!siStudy(st, I.doc, hp.studyId(), stored)) return;
        if (!check("hydraulic_canvas_ctrl_z_restoration_persisted",
                   stored.at("params").at("circuit") == I.before, stored)) return;
        nlohmann::json cad;
        std::string error;
        if (!st.worker.call("doc_tree", {{"doc_id", I.doc}}, cad, error, 15000) ||
            cad.contains("code") || !cad.contains("tree") || !cad["tree"].is_object()) {
            siFail("hydraulic_cad_history_after_undo_read", error.empty() ? cad.dump() : error); return;
        }
        auto geometry = cad["tree"];
        geometry.erase("studies");
        const auto& baseline = I.report["hydraulic_keyboard_cad_baseline"];
        const auto mirrorFeatures = st.docMirror.tree().value("features", nlohmann::json::array());
        if (!check("hydraulic_canvas_ctrl_z_preserves_cad_document_history",
                   st.docMirror.docId() == I.doc &&
                   st.docMirror.revision() == cad.value("revision", -1) &&
                   mirrorFeatures == baseline["mirror_features"] && geometry == baseline["geometry"],
                   {{"baseline", baseline}, {"mirror_revision_after", st.docMirror.revision()},
                    {"native_revision_after", cad.value("revision", -1)},
                    {"mirror_features_after", mirrorFeatures}, {"geometry_after", geometry}})) return;
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(I.source.x, I.source.y);
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_Z, true);
        I.report["actions"].push_back({{"action", "Undo the two-click connection using Ctrl+Z before drag-connect"},
                                       {"key", "Ctrl+Z"}, {"pointer", {I.source.x, I.source.y}}});
        siNext(); break;
    }
    case 305: {
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(I.source.x, I.source.y);
        if (!io.KeyCtrl || !ImGui::IsKeyDown(ImGuiKey_Z)) return;
        io.AddKeyEvent(ImGuiKey_Z, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        siNext(); break;
    }
    case 306: {
        if (ImGui::GetIO().KeyCtrl || ImGui::IsKeyDown(ImGuiKey_Z)) return;
        auto& hp = st.simManager->hydraulic();
        if (!check("hydraulic_canvas_ctrl_z_removes_click_connection",
                   hp.circuit() == I.report["hydraulic_before_click_connection"],
                   {{"before_click_connection", I.report["hydraulic_before_click_connection"]},
                    {"after_undo", hp.circuit()}})) return;
        const auto a = hp.portScreenPosition(I.pump, "T");
        const auto b = hp.portScreenPosition(I.tank, "S");
        if (!check("hydraulic_canvas_drag_connection_port_positions",
                   std::isfinite(a.first) && std::isfinite(a.second) &&
                   std::isfinite(b.first) && std::isfinite(b.second) &&
                   (a.first != 0.0f || a.second != 0.0f) && (b.first != 0.0f || b.second != 0.0f) &&
                   std::hypot(a.first - b.first, a.second - b.second) > ImGui::GetIO().MouseDragThreshold,
                   {{"pump_T", {a.first, a.second}}, {"reservoir_S", {b.first, b.second}}})) return;
        I.source = ImVec2(a.first, a.second);
        I.target = ImVec2(b.first, b.second);
        I.phase = 0;
        I.report["actions"].push_back({
            {"action", "Drag directly from pump suction port to reservoir suction port"},
            {"input", "held_pointer_drag_without_imgui_payload"},
            {"source", {I.source.x, I.source.y}}, {"target", {I.target.x, I.target.y}}});
        ImGui::GetIO().AddMousePosEvent(I.source.x, I.source.y);
        siGo(308); break;
    }
    case 308: {
        auto& io = ImGui::GetIO();
        const auto at = [&](ImVec2 point) {
            return std::fabs(io.MousePos.x - point.x) <= 2.0f &&
                   std::fabs(io.MousePos.y - point.y) <= 2.0f;
        };
        const ImVec2 midpoint((I.source.x + I.target.x) * 0.5f,
                              (I.source.y + I.target.y) * 0.5f);
        // Port wiring tracks a held pointer, not an ImGui drag/drop payload.
        // Consume each input frame and hold over the target before releasing.
        // A focused window also reports the desktop cursor every frame, so resend the held
        // position each time or a press or release lands wherever the real mouse is.
        io.AddMousePosEvent(I.phase < 2 ? I.source.x : I.phase == 2 ? midpoint.x : I.target.x,
                            I.phase < 2 ? I.source.y : I.phase == 2 ? midpoint.y : I.target.y);
        if (I.phase == 0) {
            if (!at(I.source)) return;
            io.AddMouseButtonEvent(0, true);
            I.phase = 1;
        } else if (I.phase == 1) {
            if (!io.MouseDown[0]) return;
            auto& hp = st.simManager->hydraulic();
            if (!check("hydraulic_canvas_drag_press_stages_without_hose",
                       hp.selectedComponentId() == I.pump &&
                       hp.circuit() == I.report["hydraulic_before_click_connection"],
                       {{"selected_component", hp.selectedComponentId()}, {"circuit", hp.circuit()},
                        {"pointer", {io.MousePos.x, io.MousePos.y}}, {"clicked", io.MouseClicked[0]},
                        {"held_s", io.MouseDownDuration[0]}, {"busy", hp.busy()},
                        {"hovered_window", GImGui->HoveredWindow ? GImGui->HoveredWindow->Name : ""},
                        {"canvas_drawn", [] {
                            const ImGuiWindow* window = nullptr;
                            for (const ImGuiWindow* w : GImGui->Windows)
                                if (std::strstr(w->Name, "/hyd_central_")) window = w;
                            return window && window->Active;
                        }()},
                        {"popup_open", ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)},
                        {"drag_payload", ImGui::GetDragDropPayload() != nullptr}})) return;
            io.AddMousePosEvent(midpoint.x, midpoint.y);
            I.phase = 2;
        } else if (I.phase == 2) {
            if (!io.MouseDown[0] || !at(midpoint)) return;
            io.AddMousePosEvent(I.target.x, I.target.y);
            I.phase = 3;
        } else if (I.phase == 3) {
            if (!io.MouseDown[0] || !at(I.target)) return;
            const auto& circuit = st.simManager->hydraulic().circuit();
            const ImVec2 delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left);
            if (!check("hydraulic_canvas_drag_held_over_target_before_release",
                       ImGui::IsMouseDragging(ImGuiMouseButton_Left) &&
                       circuit == I.report["hydraulic_before_click_connection"],
                       {{"drag_delta", {delta.x, delta.y}}, {"circuit", circuit}})) return;
            I.phase = 4;
        } else if (I.phase == 4) {
            io.AddMouseButtonEvent(0, false);
            I.phase = 5;
        } else {
            if (io.MouseDown[0]) return;
            siGo(307);
        }
        break;
    }
    case 307: {
        auto& hp = st.simManager->hydraulic();
        const auto hoses = hp.circuit().value("hoses", nlohmann::json::array());
        const auto expectedEnds = nlohmann::json::array({
            {{"component_id", I.pump}, {"port", "T"}},
            {{"component_id", I.tank}, {"port", "S"}}});
        if (!check("hydraulic_canvas_drag_release_connects_ports",
                   hoses.size() == 1 && hoses[0].value("connections", nlohmann::json::array()) == expectedEnds &&
                   hp.circuit().value("components", nlohmann::json::array()) == I.before["components"],
                   hp.circuit())) return;
        nlohmann::json stored;
        if (!siStudy(st, I.doc, hp.studyId(), stored)) return;
        if (!check("hydraulic_canvas_drag_connection_persisted",
                   stored.at("params").at("circuit") == hp.circuit(), stored)) return;
        I.hose = hoses[0].value("id", std::string());
        I.report["hydraulic_drag_created_hose"] = hoses[0];
        if (!check("hydraulic_drag_created_hose_identity",
                   !I.hose.empty() && !hoses[0].value("net_name", std::string()).empty(),
                   hoses[0])) return;
        I.fidelityCase = 0;
        I.capture = I.dir + "/03_hydraulic_gestures.png";
        siGo(200); break;
    }
    case 200:
        if (!st.simManager->hydraulic().setComponentParams(st, I.pump,
                {{"pump_type", "gear"}, {"displacement_cc_rev", 16.0}, {"speed_rpm", 1450.0},
                 {"vol_efficiency", 0.95}, {"mech_efficiency", 0.9}})) {
            siFail("hydraulic_pump_fixture", st.simManager->hydraulic().lastError()); return;
        }
        siGo(197); break;
    case 197:
        if (!st.simManager->hydraulic().setComponentParams(st, I.tank, {{"volume_l", 60.0}})) {
            siFail("hydraulic_reservoir_fixture", st.simManager->hydraulic().lastError()); return;
        }
        siNext(); break;
    case 198:
        if (!st.simManager->hydraulic().addHose(st, "Native return",
                {{I.pump, "P"}, {I.tank, "T"}}, 1000.0, 12.7, 40.0)) {
            siFail("hydraulic_return_fixture", st.simManager->hydraulic().lastError()); return;
        }
        siNext(); break;
    case 199: {
        auto& hp = st.simManager->hydraulic();
        auto definition = hp.simulationDefinition();
        definition["duration_s"] = 0.02;
        definition["output_dt_s"] = 0.01;
        definition["max_step_s"] = 0.01;
        definition["fluid"] = {{"density_kgm3", 870.0}, {"bulk_modulus_bar", 15000.0},
                                {"viscosity_cst", 32.0}, {"air_fraction", 0.002},
                                {"remark", "retained-fluid-metadata"}};
        std::string error;
        // Author the runnable fixture canonically; bad edits and Runs use real GUI controls.
        if (!hp.configureSimulation(st, definition, error)) { siFail("hydraulic_sim_fixture", error); return; }
        hp.openSimulationSetup();
        siGo(201); break;
    }
    case 201: {
        auto& hp = st.simManager->hydraulic();
        // No control can enter these; the check behind the form must refuse an agent's.
        const char* keys[] = {"density_kgm3", "density_kgm3", "density_kgm3", "density_kgm3",
                              "bulk_modulus_bar", "viscosity_cst", "air_fraction"};
        const char* labels[] = {"Density", "Density", "Density", "Density",
                                "Bulk modulus", "Viscosity", "Air fraction"};
        const nlohmann::json bad[] = {"bad", true, 0.0, -1.0, "bad", false, 0.2};
        I.before = hp.simulationDefinition();
        for (int c = 0; c < 7; ++c) {
            auto edited = I.before;
            edited["fluid"][keys[c]] = bad[c];
            const std::string expected = std::string("Fluid: ") + labels[c] +
                (c == 6 ? " must be from 0 to less than 0.2." : " must be above zero.");
            std::string error;
            const bool accepted = hp.configureSimulation(st, edited, error);
            if (!check("hydraulic_modeled_fluid_invalid_apply_atomic_with_error",
                       !accepted && error == expected && hp.lastError() == error &&
                           hp.simulationDefinition() == I.before,
                       {{"error", error}, {"native_setup", hp.simulationDefinition()}})) return;
        }
        siNext(); break;
    }
    case 202: {
        if (!siExpand("More simulation settings", "Open the advanced hydraulic simulation settings")) return;
        if (siSetting(("/initial/" + I.hose + "/pressure_bar").c_str(), "-5")) siNext();
        break;
    }
    case 203: {
        auto& hp = st.simManager->hydraulic();
        const auto* refused = shotItem("Undo edit");
        if (!refused) { shotScrollTo("Undo edit"); return; }
        if (!check("hydraulic_start_pressure_refused_atomically", hp.simulationDefinition() == I.before,
                   {{"native_setup", hp.simulationDefinition()},
                    {"rendered_items", ui::audit::observedItems()}})) return;
        if (siFocusDraft(("/initial/" + I.hose + "/pressure_bar").c_str())) siNext();
        break;
    }
    case 204: {
        std::string draft;
        if (!siReadText(draft, ("/initial/" + I.hose + "/pressure_bar").c_str())) return;
        if (!check("hydraulic_invalid_draft_preserved", draft == "-5", draft)) return;
        if (!siSeek("Undo edit", p)) return;
        siGesture(p, p, false, "Go back to the stored start pressure");
        siNext(); break;
    }
    case 205:
        if (siSetting("/fluid/remark", "edited by a person")) siNext();
        break;
    case 206: {
        auto expected = I.before;
        expected["fluid"]["remark"] = "edited by a person";
        const auto current = st.simManager->hydraulic().simulationDefinition();
        if (!check("hydraulic_unknown_setting_edited_and_rest_untouched", current == expected, current)) return;
        st.simManager->handleCommand(st, "sim_hyd_hose");
        siGo(210); break;
    }
    case 210:
    case 217: {
        if (!siExpand("Hoses", I.step == 210 ? "Open the circuit's hose list" :
                                               "Open hoses to restore physical geometry")) return;
        const auto* list = shotItem("Hoses", false);
        if (!list) return;
        const auto& windowName = (*list)["window"].get_ref<const std::string&>();
        const auto* window = ImGui::FindWindowByName(windowName.c_str());
        if (!window) return;
        // drawCircuitForm scopes each kit row by the actual hose ID, then "hose".
        // Its drawn title is not the observed native label of the invisible hit item.
        const ImGuiID hoseScope = ImHashStr(I.hose.c_str(), 0, window->ID);
        const ImGuiID rowScope = ImHashStr("hose", 0, hoseScope);
        const ImGuiID hitId = ImHashStr("##kit_rowhit", 0, rowScope);
        const nlohmann::json* target = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("window", std::string()) == windowName &&
                item.value("native_label", std::string()) == "##kit_rowhit" &&
                item.value("id", ImGuiID(0)) == hitId && item.value("enabled", true)) {
                target = &item; break;
            }
        if (!target || !target->value("visible", false)) {
            shotScrollTo("##kit_rowhit", windowName.c_str(), true, target);
            return;
        }
        I.report["actions"].push_back({{"action", "Locate exact drag-created hose list row"},
                                       {"hose", I.report["hydraulic_drag_created_hose"]},
                                       {"item", *target}});
        p = shotPoint(*target);
        siGesture(p, p, false, I.step == 210 ?
            "Select the gesture-created hose for its native geometry editor" :
            "Select the same hose to restore positive handoff geometry");
        siNext(); break;
    }
    case 211:
        if (!siExpand("More hose settings", "Open the gesture-created hose's advanced settings")) return;
        if (siSetting("/wall_bulk_modulus_bar", "0")) siNext();
        break;
    case 212: {
        if (!shotItem("Undo edit")) { shotScrollTo("Undo edit"); return; }
        bool untouched = false;
        for (const auto& hose : st.simManager->hydraulic().circuit()["hoses"])
            untouched |= hose.value("id", std::string()) == I.hose && !hose.contains("wall_bulk_modulus_bar");
        if (!check("hydraulic_zero_wall_stiffness_refused", untouched,
                   st.simManager->hydraulic().circuit()["hoses"])) return;
        if (!siSeek("Undo edit", p)) return;
        siGesture(p, p, false, "Go back to a rigid hose wall");
        siNext(); break;
    }
    case 213:
        if (I.textPhase == 0 && !siField("len", p)) return;
        if (siType("0", p, true, "Type a zero length for the gesture-created hose")) siNext();
        break;
    case 214: {
        auto& hp = st.simManager->hydraulic();
        nlohmann::json stored;
        if (!siStudy(st, I.doc, hp.studyId(), stored)) return;
        bool zero = false;
        for (const auto& hose : hp.circuit()["hoses"])
            zero |= hose.value("id", std::string()) == I.hose && hose.value("length_mm", -1.0) == 0.0;
        if (!check("hydraulic_zero_hose_length_applied_and_persisted", zero &&
                   stored.at("params").at("circuit") == hp.circuit(), stored)) return;
        hp.openSimulationSetup();
        siNext(); break;
    }
    case 215:
        if (!siFooterAction("Run simulation", p)) return;
        siGesture(p, p, false, "Run real native hydraulic simulation with zero-volume suction hose");
        siNext(); break;
    case 216: {
        auto& hp = st.simManager->hydraulic();
        const auto& result = hp.simulateResult();
        if (!result.is_object() || result.empty()) {
            if (!hp.lastError().empty()) siFail("hydraulic_zero_length_simulation", hp.lastError());
            return;
        }
        const auto& samples = result.at("time_s");
        const auto& series = result.at("components").at(I.pump).at("series");
        const auto& flow = series.at("flow_lpm");
        const auto& pressure = series.at("pressure_bar");
        bool actualFlow = samples.size() >= 3 && flow.size() == samples.size() && pressure.size() == samples.size();
        // Both pump ports return to the reservoir: zero differential pressure means zero leakage.
        const double expectedFlow = 16.0 * 1450.0 / 1000.0;
        for (size_t sample = 0; actualFlow && sample < flow.size(); ++sample)
            actualFlow &= flow[sample].is_number() && pressure[sample].is_number() &&
                          std::isfinite(flow[sample].get<double>()) &&
                          std::abs(flow[sample].get<double>() - expectedFlow) < 1e-3 &&
                          std::abs(pressure[sample].get<double>()) < 1e-6;
        if (!check("hydraulic_zero_length_native_solver_flow_invariant", actualFlow, result)) return;
        I.capture = I.dir + "/hydraulic_zero_length_native_result.png";
        I.afterCapture = [](AppState& state) { state.simManager->handleCommand(state, "sim_hyd_hose"); };
        siNext(); break;
    }
    case 218:
        if (I.textPhase == 0 && !siField("len", p)) return;
        if (siType("1000", p, true, "Restore the hose length for the handoff")) siNext();
        break;
    case 219: {
        bool restored = false;
        for (const auto& hose : st.simManager->hydraulic().circuit()["hoses"])
            restored |= hose.value("id", std::string()) == I.hose && hose.value("length_mm", -1.0) == 1000.0;
        if (!check("hydraulic_hose_length_restored", restored, st.simManager->hydraulic().circuit()["hoses"])) return;
        st.simManager->handleCommand(st, "sim_hyd_piping");
        I.edited = st.simManager->hydraulic().handoffDefinition();
        I.edited["supply_pressure_bar"] = 160.0;
        I.edited["flow_lpm"] = 20.0;
        I.edited["load_pressure_bar"] = 5.0;
        I.edited["native_note"] = {{"authored", true}};
        std::string error;
        if (!st.simManager->hydraulic().configureHandoff(st, I.edited, error)) {
            siFail("hydraulic_handoff_fixture", error); return;
        }
        siNext(); break;
    }
    case 220:
        if (I.textPhase == 0 && !siField("load", p)) return;
        if (siType("0", p, true, "Type an explicit zero load pressure")) siNext();
        break;
    case 221:
        if (I.textPhase == 0 && !siField("tol", p)) return;
        if (siType("0", p, true, "Type a zero verification tolerance")) siNext();
        break;
    case 222:
        if (!siExpand("Hose and oil details", "Open the hose and oil details")) return;
        if (siSetting("/default_length_mm", "1200")) siNext();
        break;
    case 223:
        I.edited["load_pressure_bar"] = 0.0;
        I.edited["tolerance_pct"] = 0.0;
        I.edited["default_length_mm"] = 1200.0;
        siGo(225); break;
    case 225: {
        auto& hp = st.simManager->hydraulic();
        nlohmann::json stored;
        if (!siStudy(st, I.doc, hp.studyId(), stored)) return;
        if (!check("hydraulic_handoff_explicit_zeros_native_persistence", hp.handoffDefinition() == I.edited &&
                   stored.value("params", nlohmann::json::object()).value("piping_handoff", nlohmann::json()) == I.edited,
                   stored)) return;
        if (!siSeek("Generate network", p)) return;
        siGesture(p, p, false, "Run native hydraulic-to-piping handoff with explicit zero load and tolerance");
        siNext(); break;
    }
    case 226: {
        auto& hp = st.simManager->hydraulic();
        const auto result = hp.handoffResult();
        if (!result.is_object() || result.empty()) {
            if (!hp.lastError().empty()) siFail("hydraulic_zero_handoff", hp.lastError());
            return;
        }
        const auto margins = result.value("margin", nlohmann::json::object()).value("per_line", nlohmann::json::object());
        bool exactZero = !margins.empty();
        for (const auto& margin : margins) {
            exactZero &= margin.value("load_pressure_bar", -1.0) == 0.0 &&
                margin.contains("pump_margin_estimate_bar") && margin["pump_margin_estimate_bar"].is_number() &&
                margin.contains("pump_margin_solved_bar") && margin["pump_margin_solved_bar"].is_number();
            if (margin.contains("line_loss_solved_bar") && margin["line_loss_solved_bar"].is_number() &&
                margin.contains("pump_margin_solved_bar") && margin["pump_margin_solved_bar"].is_number())
                exactZero &= std::abs(margin["pump_margin_solved_bar"].get<double>() +
                                      margin["line_loss_solved_bar"].get<double>() - 160.0) < 1e-3;
        }
        const auto checks = result.value("verify", nlohmann::json::object()).value("checks", nlohmann::json::array());
        bool zeroTolerance = !checks.empty();
        for (const auto& row : checks) zeroTolerance &= row.value("tolerance_pct", -1.0) == 0.0;
        if (!check("hydraulic_handoff_zero_load_margin_and_exact_tolerance_executed",
                   result.value("stage", std::string()) == "solved" && exactZero && zeroTolerance, result)) return;
        I.capture = I.dir + "/hydraulic_zero_handoff_native_result.png";
        siNext(); break;
    }
    case 227:
        if (!siSeek("Open in Piping", p)) return;
        siGesture(p, p, false, "Open actual generated solved piping network");
        siNext(); break;
    case 228:
        if (st.simManager->piping().networkStudyId().empty()) return;
        I.pipeBase = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Solve);
        I.fidelityCase = 0;
        st.ribbonTab = ui::kRibbonTabPiping;
        siGo(250); break;
    case 250:
        st.simManager->handleCommand(st, "sim_piping_solve");
        I.before = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Solve);
        I.edited = I.pipeBase;
        I.edited["network_type"] = I.fidelityCase == 2 ? "gas" : "liquid";
        I.edited["fluid"] = I.fidelityCase == 0 ? nlohmann::json{{"name", "water"}, {"T_C", 80.0}} :
            I.fidelityCase == 1 ? nlohmann::json{{"name", "water"}, {"T", 293.15}, {"T_C", 80.0}} :
                                 nlohmann::json{{"name", "ch4"}, {"T", 293.15}, {"T_C", 80.0}};
        if (I.fidelityCase == 2) {
            I.edited["boundary"] = nlohmann::json::array();
            for (const auto& run : I.edited["piping"]["runs"]) {
                const auto id = run.value("id", std::string());
                I.edited["boundary"].push_back({{"run", id}, {"end", "start"}, {"pressure", 400.0}});
                I.edited["boundary"].push_back({{"run", id}, {"end", "end"}, {"mass_demand", 1.0}});
            }
        }
        siNext(); break;
    case 251: {
        // Which of T and T_C a fluid is written with is an agent's choice; the form shows one temperature.
        std::string error;
        if (!st.simManager->piping().configureSetup(st, ui::PipingPanel::Form::Solve, I.edited, error)) {
            if (pipingNow() - I.stepStarted > 20.0) siFail("piping_fluid_setup", error);
            return;
        }
        siGo(253); break;
    }
    case 253: {
        auto& pp = st.simManager->piping();
        nlohmann::json stored;
        if (!siStudy(st, I.doc, pp.networkStudyId(), stored)) return;
        if (!check("piping_native_fluid_definition_persisted_exactly",
                   pp.setupDefinition(ui::PipingPanel::Form::Solve)["fluid"] == I.edited["fluid"] &&
                   stored.value("params", nlohmann::json::object()).value("fluid", nlohmann::json()) == I.edited["fluid"],
                   stored)) return;
        if (!siSeek("Solve network", p)) return;
        siGesture(p, p, false, "Run actual piping network solver with exact fluid temperature semantics");
        siNext(); break;
    }
    case 254: {
        auto& pp = st.simManager->piping();
        const auto result = pp.solveResult();
        if (!result.is_object() || result.empty()) {
            if (!pp.lastError().empty()) siFail("piping_fluid_solver_refused", pp.lastError());
            return;
        }
        const auto links = result.value("links", nlohmann::json::array());
        const auto fluid = result.value("fluid", nlohmann::json::object());
        bool native = result.value("converged", false) && !links.empty();
        if (I.fidelityCase < 2) {
            const double rho = I.fidelityCase == 0 ? 971.79 : 998.21;
            const double mu = I.fidelityCase == 0 ? 0.0003540 : 0.0010016;
            native &= std::abs(fluid.value("rho", 0.0) - rho) < 1e-5 &&
                      std::abs(fluid.value("mu", 0.0) - mu) < 1e-9;
            for (const auto& link : links) {
                const double velocity = std::abs(link.value("velocity_ms", 0.0));
                const double diameter = link.value("id_mm", 0.0) * 0.001;
                const double re = link.value("reynolds", 0.0);
                const double expected = rho * velocity * diameter / mu;
                native &= std::isfinite(re) && expected > 0.0 && std::abs(re - expected) < expected * 0.01;
            }
            if (!check(I.fidelityCase == 0 ? "piping_water_celsius_native_properties_and_reynolds" :
                                            "piping_kelvin_over_celsius_native_properties_and_reynolds", native, result)) return;
            if (I.fidelityCase == 0) I.fidelityBase = result;
            else {
                bool changed = true;
                for (const auto& link : links) {
                    bool matched = false;
                    for (const auto& hot : I.fidelityBase["links"])
                        if (hot["id"] == link["id"]) {
                            matched = true;
                            const double ratio = hot.value("reynolds", 0.0) / link.value("reynolds", 1.0);
                            const double expected = (971.79 / 0.0003540) / (998.21 / 0.0010016);
                            changed &= std::abs(ratio - expected) < expected * 0.01;
                        }
                    changed &= matched;
                }
                if (!check("piping_temperature_alias_changes_actual_hydraulics",
                           changed, {{"hot_native_result", I.fidelityBase}, {"kelvin_native_result", result}})) return;
            }
        } else {
            native &= fluid.value("name", std::string()) == "methane" &&
                      std::abs(fluid.value("T_K", 0.0) - 293.15) < 1e-6 &&
                      fluid.value("rho_std_kgm3", 0.0) > 0.0 && fluid.value("mu", 0.0) > 0.0;
            for (const auto& link : links)
                native &= std::abs(std::abs(link.value("mass_flow_kgh", 0.0)) - 1.0) < 1e-4 &&
                          link.value("reynolds", 0.0) > 0.0;
            if (!check("piping_ch4_alias_native_gas_temperature_and_massflow", native, result)) return;
        }
        I.report["piping_fidelity_runs"].push_back({{"fluid_definition", I.edited["fluid"]}, {"native_result", result}});
        I.capture = I.dir + "/piping_fluid_" + std::to_string(I.fidelityCase) + "_native_result.png";
        if (++I.fidelityCase < 3) I.afterCapture = [](AppState&) { siGo(250); };
        else I.afterCapture = [](AppState& state) {
            state.simManager->handleCommand(state, "sim_piping_solve");
            siGo(261);
        };
        break;
    }
    case 261:
        if (!siSeek("Conditions", p)) return;
        siGesture(p, p, false, "Expose actual piping boundary assignments and run-end sources");
        siNext(); break;
    case 262: {
        std::string source;
        for (const auto& item : ui::audit::observedItems()) {
            const auto label = item.value("label", std::string());
            if (label.find(" end###run_port") != std::string::npos) { source = label; break; }
        }
        if (source.empty()) { shotScrollTo("Run ends"); return; }
        I.before = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Solve);
        if (!siDragItems(source.c_str(), "Pick run end", "Drag actual native pipe port across an agent setup refresh")) return;
        siNext(); break;
    }
    case 263:
        // Held-drag processing observes the immutable payload and performs the native same-ID
        // external edit/refresh before delivery. It never constructs a test payload.
        siNext(); break;
    case 264: {
        auto& pp = st.simManager->piping();
        const auto current = pp.setupDefinition(ui::PipingPanel::Form::Solve);
        if (!check("piping_stale_generation_real_drag_delivery_refused",
                   !I.dragOrigin.empty() && current["boundary"] == I.before["boundary"] &&
                   current["design"] != I.before["design"] &&
                   !pp.acceptsSetupDrag(st, ui::PipingPanel::Form::Solve, I.dragOrigin) &&
                   pp.acceptsSetupDrag(st, ui::PipingPanel::Form::Solve,
                                       pp.setupDragOrigin(st, ui::PipingPanel::Form::Solve)),
                   {{"actual_drag_origin", I.dragOrigin}, {"before_native_setup", I.before},
                    {"after_native_refresh_and_delivery", current}})) return;
        st.simManager->handleCommand(st, "sim_piping_flow");
        I.fidelityCase = 0;
        siGo(270); break;
    }
    case 270: {
        auto& pp = st.simManager->piping();
        if (pp.busy()) return;
        I.before = pp.setupDefinition(ui::PipingPanel::Form::Flow);
        I.edited = I.before;
        const auto& run = pp.network()["runs"][0];
        I.edited["run_id"] = run["id"];
        I.edited["inlet"] = {{"point", run["path"][0]}, {"normal", {-1.0, 0.0, 0.0}}};
        I.edited["outlet"] = {{"point", run["path"].back()}, {"normal", {1.0, 0.0, 0.0}}};
        I.edited["fluid"] = "water";
        I.edited["mean_velocity_ms"] = I.fidelityCase == 0 ? nlohmann::json() : nlohmann::json(1.0);
        I.edited["flow_m3s"] = nullptr;
        I.edited.erase("density_kgm3");
        I.edited.erase("viscosity_pas");
        if (I.fidelityCase == 1) {
            I.edited["density_kgm3"] = nullptr; I.edited["viscosity_pas"] = nullptr;
        } else if (I.fidelityCase == 2) I.edited["density_kgm3"] = 997.0;
        else if (I.fidelityCase == 3) {
            I.edited["density_kgm3"] = 997.0; I.edited["viscosity_pas"] = 0.0008;
        } else if (I.fidelityCase == 4) I.edited["density_kgm3"] = nullptr;
        else if (I.fidelityCase == 5) {
            I.edited["density_kgm3"] = nullptr; I.edited["viscosity_pas"] = 0.0008;
        }
        siNext(); break;
    }
    case 271: {
        std::string error;
        const bool accepted = st.simManager->piping().configureSetup(st, ui::PipingPanel::Form::Flow, I.edited, error);
        I.report["piping_cfd_setup_reply"] = {{"case", I.fidelityCase}, {"accepted", accepted}, {"error", error}};
        siGo(273); break;
    }
    case 273: {
        auto& pp = st.simManager->piping();
        const bool accepted = I.fidelityCase == 3 || I.fidelityCase == 4;
        const std::string expected = accepted ? "" :
            I.fidelityCase == 0 ? "Enter either a mean velocity or a flow, above zero." :
                                  "A custom fluid needs both density and viscosity, above zero.";
        const auto current = pp.setupDefinition(ui::PipingPanel::Form::Flow);
        if (!check(accepted ? "piping_cfd_paired_custom_or_lone_null_applied" :
                             "piping_cfd_null_rate_or_unpaired_custom_refused_atomically",
                   (accepted ? current == I.edited : current == I.before) &&
                       I.report["piping_cfd_setup_reply"]["accepted"] == accepted &&
                       I.report["piping_cfd_setup_reply"]["error"] == expected,
                   {{"reply", I.report["piping_cfd_setup_reply"]}, {"draft", I.edited},
                    {"native_setup", current}})) return;
        if (accepted) {
            nlohmann::json listed, persisted;
            std::string error;
            if (!st.worker.call("sim_study_list", {{"doc_id", I.doc}}, listed, error)) {
                siFail("piping_cfd_native_store", error); return;
            }
            for (const auto& record : listed.value("studies", nlohmann::json::array())) {
                const auto parameters = record.value("params", nlohmann::json::object());
                if (record.value("type", std::string()) == "pipe_flow" &&
                    parameters.value("network_id", std::string()) == pp.networkStudyId() &&
                    parameters.value("run_id", std::string()) == I.edited.value("run_id", std::string()))
                    persisted = parameters;
            }
            bool exact = !persisted.empty() && persisted.value("fluid", std::string()) == "water" &&
                persisted.value("mean_velocity_ms", 0.0) == 1.0 &&
                persisted.contains("flow_m3s") && persisted["flow_m3s"].is_null();
            for (const char* key : {"density_kgm3", "viscosity_pas"}) {
                exact &= persisted.contains(key) == I.edited.contains(key);
                if (I.edited.contains(key) && persisted.contains(key)) exact &= persisted[key] == I.edited[key];
            }
            if (!check("piping_cfd_nullable_rate_and_custom_pair_native_persistence", exact, persisted)) return;
        }
        if (++I.fidelityCase < 6) siGo(270);
        else siNext();
        break;
    }
    case 274:
        if (!siPipingSettings()) return;
        I.before = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Flow);
        siNext(); break;
    case 275:
        if (siSetting("/cells_across", "3")) siNext();
        break;
    case 276: {
        if (!shotItem("Undo edit")) { shotScrollTo("Undo edit"); return; }
        const auto current = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Flow);
        if (!check("piping_cfd_cells_refused_atomically", current == I.before, current)) return;
        if (siFocusDraft("/cells_across")) siNext();
        break;
    }
    case 277: {
        std::string draft;
        if (!siReadText(draft, "/cells_across")) return;
        if (!check("piping_cfd_refused_draft_preserved", draft == "3", draft)) return;
        siNext(); break;
    }
    case 278:
        if (siSetting("/cells_across", "24")) siNext();
        break;
    case 279: {
        auto expected = I.before;
        expected["cells_across"] = 24;
        const auto current = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Flow);
        if (!check("piping_cfd_cells_applied_and_rest_untouched", current == expected, current)) return;
        siGo(20); break;
    }
    case 20:
        st.simManager->handleCommand(st, "sim_piping_route");
        st.ribbonTab = ui::kRibbonTabPiping;
        siNext(); break;
    case 21:
        if (!siSeek("Start from face", q) || !siFacePoint(st)) return;
        siGesture(I.facePoint, q, true, "Drag real CAD face to piping route start");
        siNext(); break;
    case 22: {
        auto& pipe = st.simManager->piping();
        const auto endpoints = pipe.routeEndpoints();
        if (!check("piping_face_endpoint", endpoints["start"].value("face", nlohmann::json()).value("_pick", nlohmann::json()) ==
                   nlohmann::json({{"body", I.face.body_id}, {"topo", I.face.topo_id}}), endpoints)) return;
        nlohmann::json stored;
        if (!siStudy(st, I.doc, pipe.networkStudyId(), stored)) return;
        if (!check("piping_endpoint_native_store", stored["params"].value("route_inputs", nlohmann::json()) ==
                   endpoints, stored)) return;
        I.capture = I.dir + "/04_piping_face.png";
        I.afterCapture = [](AppState& state) { state.simManager->handleCommand(state, "sim_piping_vessel"); };
        siNext(); break;
    }
    case 23:
        if (!siDragItems("Vertical receiver", "Apply preset here", "Copy vertical receiver preset to vessel setup")) return;
        siNext(); break;
    case 24: {
        const auto parameters = st.simManager->piping().setupDefinition(ui::PipingPanel::Form::Vessel);
        if (!check("vessel_preset_native_values", parameters.value("orientation", std::string()) == "vertical" &&
                   parameters.value("inner_diameter_mm", 0.0) == 1000.0 &&
                   parameters.value("tan_tan_length_mm", 0.0) == 2000.0 &&
                   parameters.value("fill_fraction", -1.0) == 0.0, parameters)) return;
        nlohmann::json studies, persisted;
        std::string error;
        if (!st.worker.call("sim_study_list", {{"doc_id", I.doc}}, studies, error, 15000) ||
            !studies.is_object() || studies.contains("code")) { siFail("vessel_native_store", error.empty() ? studies.dump() : error); return; }
        for (const auto& study : studies.value("studies", nlohmann::json::array()))
            if (study.value("type", std::string()) == "vessel") persisted = study.value("params", nlohmann::json::object());
        if (!check("vessel_preset_persisted", persisted == parameters, persisted)) return;
        I.capture = I.dir + "/05_vessel_preset.png";
        I.afterCapture = [&I](AppState& state) {
            state.simManager->handleCommand(state, "sim_firmware_setup");
            I.before = state.simManager->activeFirmwareScenario();
        };
        siNext(); break;
    }
    case 25:
        if (!siDragItems("GPIO edges", "Drop stimulus here to add track", "Drop GPIO stimulus into native firmware scenario")) return;
        siNext(); break;
    case 26: {
        const auto scenario = st.simManager->activeFirmwareScenario();
        const size_t before = I.before.is_object() ? I.before.value("tracks", nlohmann::json::array()).size() : 0;
        if (!check("firmware_track_drop", scenario.is_object() &&
                   scenario.value("tracks", nlohmann::json::array()).size() == before + 1 &&
                   scenario["tracks"].back().value("kind", std::string()) == "gpio_edges", scenario)) return;
        I.capture = I.dir + "/06_firmware_stimulus.png";
        I.report["not_run"].push_back({{"name", "firmware_emulator_execution"},
            {"reason", "This isolated scenario authors setup tracks, not firmware source or an ELF; no emulator execution is claimed."}});
        I.afterCapture = [&I](AppState& st) {
        nlohmann::json schematic;
        std::string err;
        if (!st.worker.call("ecad_design", {{"request", "RC low-pass filter with 1000 Hz cutoff"},
                    {"name", "Interactive RC circuit"}}, schematic, err) ||
            schematic.contains("code") || !schematic.value("ok", false)) {
            siFail("circuit_recipe", err.empty() ? schematic.dump() : err); return;
        }
        st.addEcadTab("sch", schematic.value("doc_id", std::string()), schematic.value("revision", 0),
                      "Interactive RC circuit");
        st.switchToTab(I.partTab);
        };
        siNext(); break;
    }
    case 27:
        st.simManager->handleCommand(st, "sim_circuit_ac");
        siNext(); break;
    case 28:
        if (!siDragItems("V(OUT)", "Probe schematic selection", "Copy native RC output-voltage probe into circuit setup")) return;
        siNext(); break;
    case 29: {
        const auto parameters = st.simManager->electronicsSetup();
        const auto probes = parameters["study"].value("probes", nlohmann::json::array());
        if (!check("circuit_probe_copy", std::count(probes.begin(), probes.end(), nlohmann::json("V(OUT)")) == 1,
                   parameters)) return;
        I.before = parameters;
        if (!siDragItems("V(OUT)", "Probe schematic selection", "Repeat circuit probe copy without duplicate")) return;
        siNext(); break;
    }
    case 30:
        if (!check("circuit_probe_duplicate_safe", st.simManager->electronicsSetup() == I.before,
                   st.simManager->electronicsSetup())) return;
        I.capture = I.dir + "/07_native_circuit_probe.png";
        I.afterCapture = [](AppState& state) {
            state.simManager->handleCommand(state, "sim_new_thermal_fea");
            siGo(30005);
        };
        siNext(); break;
    case 30005:
        I.study = st.simManager->activeStudyId();
        I.edited = st.simManager->activeStudyDefinition();
        I.edited["material"] = {{"k_w_mk", 160.0}, {"cp_j_kgk", 900.0}, {"density_g_cm3", 2.7}};
        I.edited["transient"] = {{"t_end_s", 0.2}, {"dt_s", 0.01}, {"t_init_c", 20.0},
                                 {"frame_times_s", {0.0, 0.1, 0.2}}, {"capacitance", "lumped"}};
        I.edited["fixtures"] = nlohmann::json::array();
        I.edited["loads"] = nlohmann::json::array({{{"faces", nlohmann::json::array({I.faceSelector})},
            {"type", "flux"}, {"magnitude", 10000.0}, {"schedule", {{"duty", 0.25}, {"period_s", 0.1}}}}});
        I.edited["fineness"] = 0.2;
        I.edited["mesh_order"] = 1;
        {
            auto authored = I.edited; // the pulse and the frame times are entered in the form
            authored["loads"][0].erase("schedule");
            authored["transient"].erase("frame_times_s");
            std::string error;
            if (!st.simManager->configureActiveStudy(st, authored, error)) {
                if (pipingNow() - I.stepStarted > 20.0) siFail("thermal_setup", error);
                return;
            }
        }
        st.simManager->handleCommand(st, "sim_parameters");
        siGo(31); break;
    // One field per time: add it, then type its value.
    case 31:
    case 312:
    case 314:
        if (!siSeek("/transient/frame_times_s/add", p)) return;
        siGesture(p, p, false, "Add a time to save");
        siGo(I.step == 31 ? 311 : I.step + 1);
        break;
    case 311:
        if (siSetting("/transient/frame_times_s/0", "0")) siNext();
        break;
    case 313:
        if (siSetting("/transient/frame_times_s/1", "0.1")) siNext();
        break;
    case 315:
        if (siSetting("/transient/frame_times_s/2", "0.2")) siGo(32);
        break;
    case 32:
        if (siItem("On and off", p)) {
            siGesture(p, p, false, "Make the heat flux switch on and off");
            siGo(320); break;
        }
        if (!siSeek("/loads/0/schedule", p)) return;
        siGesture(p, p, false, "Open the heat flux patterns");
        return;
    case 320:
        if (siSetting("/loads/0/schedule/duty", "0.25")) siNext();
        break;
    case 321:
        if (siSetting("/loads/0/schedule/period_s", "0.1")) siGo(33);
        break;
    case 33: {
        const auto definition = st.simManager->activeStudyDefinition();
        if (!check("thermal_native_editor_applied", definition.value("transient", nlohmann::json()) ==
                   I.edited["transient"] && definition["loads"][0].value("schedule", nlohmann::json()) ==
                   I.edited["loads"][0]["schedule"], definition)) return;
        if (!siSeek("Run Thermal FEA", p)) return;
        siGesture(p, p, false, "Run real transient conduction using pulsed native schedule");
        siNext(); break;
    }
    case 34:
    case 35:
        siNext(); break;  // native asynchronous export/preparation may still be launching
    case 36: {
        if (st.simManager->runUi().running) return;
        const auto result = st.simManager->activeStudyResult();
        if (!result.is_object() || !result.value("transient", false)) return;
        bool middle = false, end = false, scheduled = false;
        for (const auto& frame : result.value("frames", nlohmann::json::array())) {
            const double t = frame.value("t_s", -1.0);
            middle |= std::abs(t - 0.1) < 1e-6;
            end |= std::abs(t - 0.2) < 1e-6;
        }
        for (const auto& flux : result.value("flux_summary", nlohmann::json::array()))
            scheduled |= flux.value("scheduled", false) && flux.value("q_w_m2", 0.0) == 10000.0;
        if (!check("thermal_native_schedule_and_frames_executed", middle && end && scheduled &&
                   result.value("n_steps", 0) >= 20, result)) return;
        I.pulsedFinalC = result["summary"].value("final_max_temp_c", 20.0);
        I.edited = st.simManager->activeStudyDefinition();
        I.edited["loads"][0]["schedule"]["duty"] = 1.0;
        I.afterCapture = [](AppState& state) { state.simManager->handleCommand(state, "sim_parameters"); };
        I.capture = I.dir + "/08_pulsed_thermal_result.png";
        siNext(); break;
    }
    case 37:
        if (siSetting("/loads/0/schedule/duty", "1")) siGo(39);
        break;
    case 39:
        if (!check("thermal_edit_invalidates_result", st.simManager->activeStudyResult().empty(),
                   st.simManager->activeStudyResult())) return;
        if (!siSeek("Run Thermal FEA", p)) return;
        siGesture(p, p, false, "Run continuous heating with otherwise identical native inputs");
        siNext(); break;
    case 40: {
        if (st.simManager->runUi().running) return;
        const auto result = st.simManager->activeStudyResult();
        if (!result.is_object() || !result.value("transient", false)) return;
        const double continuous = result["summary"].value("final_max_temp_c", 20.0);
        if (!check("thermal_duty_changes_solver_output", continuous > I.pulsedFinalC + 1e-4,
                   {{"pulsed_final_max_temp_c", I.pulsedFinalC},
                    {"continuous_final_max_temp_c", continuous}, {"native_result", result}})) return;
        I.capture = I.dir + "/09_continuous_thermal_result.png";
        I.afterCapture = [](AppState& state) {
            state.simManager->handleCommand(state, "sim_new_flow");
            siGo(30006);
        };
        siNext(); break;
    }
    case 30006:
        st.simManager->configureActiveFlow(st, 0, 7.0f, 3.0f, 0);
        st.simManager->handleCommand(st, "sim_flow_bc");
        I.before = st.simManager->activeStudyDefinition();
        siGo(41); break;
    case 41:
        if (!siSeek("-Y", p)) return;
        siGesture(p, p, false, "Choose the incoming-flow direction while retaining exact angles");
        siNext(); break;
    case 42: {
        const auto definition = st.simManager->activeStudyDefinition();
        if (!check("flow_direction_native_store", definition["flow"].value("dir", -1) == 3 &&
                   definition["flow"]["aoa"] == I.before["flow"]["aoa"] &&
                   definition["flow"]["sideslip"] == I.before["flow"]["sideslip"], definition)) return;
        I.capture = I.dir + "/10_flow_direction.png";
        I.afterCapture = [](AppState& state) {
            state.simManager->handleCommand(state, "sim_new_topology");
            siGo(30007);
        };
        siNext(); break;
    }
    case 30007:
        st.simManager->handleCommand(st, "sim_fixture");
        siGo(43); break;
    case 43:
        if (st.simManager->wantsViewportFacePick(st)) {
            if (!siSeek("Picking\xe2\x80\xa6", p)) return;
            siGesture(p, p, false, "Disarm topology click-picking before drag");
            return;
        }
        if (!siSeek("Drop a face here", q) || !siFacePoint(st)) return;
        siGesture(I.facePoint, q, true, "Drag real domain face to topology native fixture");
        siNext(); break;
    case 44: {
        const auto definition = st.simManager->activeTopologyStudy();
        const auto fixtures = definition.value("fixtures", nlohmann::json::array());
        bool picked = false;
        for (const auto& fixture : fixtures)
            for (const auto& face : fixture.value("faces", nlohmann::json::array()))
                picked |= face.value("_pick", nlohmann::json()) ==
                          nlohmann::json({{"body", I.face.body_id}, {"topo", I.face.topo_id}});
        if (!check("topology_face_native_fixture", picked, definition)) return;
        I.capture = I.dir + "/11_topology_face.png";
        I.afterCapture = [](AppState& st) {
        st.simManager->handleCommand(st, "sim_em_sweep");
        st.simManager->handleCommand(st, "sim_em_boundary");
        };
        siNext(); break;
    }
    case 45:
        if (!siExpand("Standard waveguide palette", "Expand actual waveguide setup palette")) return;
        siNext(); break;
    case 46:
        if (!siDragItems("WR-75", "Apply waveguide preset", "Copy WR-75 waveguide preset into EM setup")) return;
        siNext(); break;
    case 47: {
        const auto parameters = st.simManager->activeEmParameters();
        if (!check("em_waveguide_native_parameters", parameters.value("standard", std::string()) == "WR-75",
                   parameters)) return;
        I.capture = I.dir + "/12_em_waveguide.png";
        I.afterCapture = [&I](AppState& st) {
        SimAuditShot assembly;
        assembly.dir = I.dir;
        const std::string why = saBuildMotionAssembly(st, assembly);
        if (!why.empty()) { siFail("motion_assembly", why); return; }
        I.doc = assembly.asmDoc;
        std::string ground;
        for (const auto& component : st.docMirror.tree().value("components", nlohmann::json::array()))
            if (component.value("name", std::string()) == "Ground") ground = component.value("id", std::string());
        const auto mates = st.docMirror.tree().value("mates", nlohmann::json::array());
        if (ground.empty() || mates.empty()) { siFail("motion_mates", st.docMirror.tree().dump()); return; }
        I.mateA = mates[0].value("id", std::string());
        const auto offset = nlohmann::json::array({1, 0, 0, 0, 0, 1, 0, 40, 0, 0, 1, 70, 0, 0, 0, 1});
        auto inserted = st.docMirror.applyOps(st.worker, nlohmann::json::array({{
            {"op", "asm_insert_component"}, {"source", {{"path", I.dir + "/simaudit_motion_arm.step+"}}},
            {"name", "Second arm"}, {"fixed", false}, {"transform", offset}}}));
        const auto arm = inserted.id_map.value("$0", std::string());
        if (!inserted.ok || arm.empty()) { siFail("motion_second_arm", inserted.error_message); return; }
        const auto refs = nlohmann::json::array({
            {{"component", ground}, {"selector", {{"kind", "face"}, {"centroid", {0.0, 0.0, 5.0}}}}},
            {{"component", arm}, {"selector", {{"kind", "face"}, {"centroid", {0.0, 0.0, 25.0}}}}}});
        auto added = st.docMirror.applyOps(st.worker, nlohmann::json::array({{
            {"op", "asm_add_mate"}, {"mate", {{"type", "distance"}, {"value", {{"value", 70.0}, {"expr", nullptr}}},
                {"align", "aligned"}, {"suppressed", false}, {"refs", refs}}}}}));
        I.mateB = added.id_map.value("$0", std::string());
        if (!added.ok || I.mateB.empty()) { siFail("motion_second_mate", added.error_message); return; }
        if (!added.aicm_path.empty()) { std::string err; st.loadDocMesh(added.aicm_path, err); }
        };
        siNext(); break;
    }
    case 48:
        st.simManager->handleCommand(st, "sim_new_motion");
        siGo(30008); break;
    case 30008: {
        I.study = st.simManager->activeStudyId();
        auto definition = st.simManager->activeStudyDefinition();
        definition["motion"]["drivers"] = nlohmann::json::array({
            {{"mate_id", I.mateA}, {"start", 60.0}, {"stop", 100.0}},
            {{"mate_id", I.mateB}, {"start", 70.0}, {"stop", 85.0}}});
        std::string error;
        if (!st.simManager->configureActiveStudy(st, definition, error)) { siFail("motion_setup", error); return; }
        I.before = st.simManager->activeStudyDefinition();
        st.simManager->handleCommand(st, "sim_motion_setup");
        siGo(49); break;
    }
    case 49:
        if (!siDragItems("Move Driver 2", "Move Driver 1", "Reorder second real assembly driver before first")) return;
        siNext(); break;
    case 50: {
        nlohmann::json persisted;
        if (!siStudy(st, I.doc, I.study, persisted)) return;
        const auto drivers = persisted["motion"].value("drivers", nlohmann::json::array());
        const auto before = I.before["motion"]["drivers"];
        if (!check("motion_reorder_preserves_native_ranges", drivers.size() == 2 &&
                   drivers[0] == before[1] && drivers[1] == before[0], persisted)) return;
        I.capture = I.dir + "/13_motion_driver_reorder.png";
        siNext(); break;
    }
    case 51:
        if (!siSeek("Done", p)) return;
        siGesture(p, p, false, "Close the Motion setup");
        siNext(); break;
    case 52:
        if (!siSeek("Motion 1", p)) return;
        siGesture(p, p, false, "Select the Motion study in the list");
        siNext(); break;
    case 53: {
        // The row shows its icon buttons while the pointer is on it; Delete is the last one.
        if (!siItem("Motion 1", q)) return;
        bool shown = false;
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("native_label", std::string()) != "##kit_iconhit" ||
                !item.value("visible", false)) continue;
            const ImVec2 centre = shotPoint(item);
            const auto& r = item["rect"];
            if (q.y < r[1].get<float>() || q.y > r[3].get<float>() || (shown && centre.x < p.x)) continue;
            p = centre;
            shown = true;
        }
        if (!shown) return;
        siGesture(p, p, false, "Click the study's delete icon");
        siNext(); break;
    }
    case 54: {
        if (!siSeek("Delete", p) || st.rpc.interactionBusy()) return;
        // Another client saves the study first, so the delete lands two revisions ahead of the app.
        nlohmann::json study, saved;
        std::string error;
        if (!siStudy(st, I.doc, I.study, study)) return;
        study["metadata"]["other_client"] = "saved";
        if (!st.worker.call("sim_study_edit", {{"doc_id", I.doc}, {"study_id", I.study}, {"study", study}},
                            saved, error, 15000) || saved.contains("code")) {
            siFail("motion_delete_outside_edit", error.empty() ? saved.dump() : error); return;
        }
        I.report["motion_delete"] = {{"shown_revision", st.docMirror.revision()},
                                     {"saved_revision", saved.value("revision", 0)}};
        siGesture(p, p, false, "Confirm deleting the Motion study");
        siNext(); break;
    }
    case 55: {
        nlohmann::json list, tree;
        std::string error;
        if (st.rpc.interactionBusy() || st.simManager->activeStudyId() == I.study) {
            if (pipingNow() - I.stepStarted > 20.0) siFail("motion_delete", "The study is still listed.");
            return;
        }
        if (!st.worker.call("sim_study_list", {{"doc_id", I.doc}}, list, error, 15000) ||
            !st.worker.call("doc_tree", {{"doc_id", I.doc}}, tree, error, 15000)) {
            siFail("motion_delete_read", error); return;
        }
        const int engine = tree.value("revision", -1);
        if (st.docMirror.revision() != engine && pipingNow() - I.stepStarted < 20.0) return;
        bool gone = true;
        for (const auto& study : list.value("studies", nlohmann::json::array()))
            gone &= study.value("id", std::string()) != I.study;
        auto& evidence = I.report["motion_delete"];
        evidence["engine_revision"] = engine;
        evidence["revision"] = st.docMirror.revision();
        if (!check("motion_delete_catches_up_with_an_edit_elsewhere",
                   gone && st.docMirror.revision() == engine &&
                   engine >= evidence["shown_revision"].get<int>() + 2, evidence)) return;
        I.capture = I.dir + "/14_motion_deleted.png";
        I.report["ok"] = true;
        I.report["seconds"] = pipingNow() - I.started;
        I.done = true;
        std::printf("siminteractive: PASS checks=%zu report=%s/report.json\n", I.report["checks"].size(), I.dir.c_str());
        std::fflush(stdout);
        break;
    }
    }
}

bool simInteractiveEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& I = g_si;
    if (!I.want) return false;
    ++st.frame;
    // The report grows with every solver result, so writing it each frame would stall the steps.
    const bool writeReport = I.done || !I.capture.empty();
    if (!I.capture.empty()) {
        writeBackbufferPng(I.capture.c_str(), dw, dh, I.done ? screenshotPath : nullptr);
        I.report["captures"].push_back(I.capture);
        I.capture.clear();
    }
    if (writeReport) {
        std::ofstream out(I.dir + "/report.json", std::ios::trunc);
        out << I.report.dump(2) << '\n';
    }
    swapScenarioFrame(st.win);
    done = I.done;
    if (done && I.failed) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}

}  // namespace scenario_detail
