// Chudware status bar — state + live agent phase (left), provider/model summary (right).
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "imgui.h"

#include "metrics.h"
#include "model_registry.h"
#include "status_bar.h"
#include "anim.h"
#include "copilot/copilot.h"  // chatModelSummary — the provider/model the next turn uses

#include "../core/app_state.h"
#include "../core/background_read.h"  // tool-setup status, read off this thread
#include "sketch_mode.h"   // C18
#include "feature_tree.h"  // long-open elapsed readout
#include "sketch3d_mode.h" // 3D sketch status readout
#include "plm/plm_quickbar.h"  // embedded per-doc PLM control
#include "parts/parts_internal.h"  // Parts Library download queue (Downloads: N token)
#include "../core/sim_client.h"
#include "sim_manager.h"
#ifndef __EMSCRIPTEN__
#include <chrono>

#include <nlohmann/json.hpp>

#include "util/managed_tools.h"
#include "../update/updater.h"
#include "web_capabilities.h"
#endif

namespace ui {

// Clip a label to `maxW` with a real ellipsis, respecting UTF-8 boundaries. The right cluster
// measures its own tokens (they are laid out at an absolute X), so anything it has to shrink
// instead of drop goes through this rather than relying on a clip rect that does not exist.
static std::string sbEllipsize(const std::string& s, float maxW) {
    static const char* kEll = "\xe2\x80\xa6";
    if (s.empty() || maxW <= 0.0f) return s;
    if (ImGui::CalcTextSize(s.c_str()).x <= maxW) return s;
    const float ew = ImGui::CalcTextSize(kEll).x;
    std::string out;
    for (std::size_t i = 0; i < s.size();) {
        std::size_t n = 1;
        const unsigned char c = (unsigned char)s[i];
        if (c >= 0xF0) n = 4; else if (c >= 0xE0) n = 3; else if (c >= 0xC0) n = 2;
        if (i + n > s.size()) n = s.size() - i;
        std::string cand = out + s.substr(i, n);
        if (ImGui::CalcTextSize(cand.c_str()).x + ew > maxW) break;
        out.swap(cand);
        i += n;
    }
    return out.empty() ? std::string(kEll) : out + kEll;
}

// Title-bar workspace names, indexed by AppState::Workspace.
static const char* kWsName[] = {"Model", "Drawing", "Simulate", "Electronics",
                                "Manufacture", "PLM", "Parts Library", "AI",
                                "Reverse Eng", "Firmware"};

#ifndef __EMSCRIPTEN__
// What the background setup of the helper programs (services/installer/tool_setup.py) has left
// on disk: its status file, and the marker file that pauses it. Read once a second on a
// background thread (core/background_read.h): done on this thread, the two file-system calls
// froze the window for as long as the disk took (150 ms and 1.1 s measured on a busy machine,
// for files that did not exist).
struct ToolSetupFiles {
    bool paused = false;
    nlohmann::json status;
    bool operator==(const ToolSetupFiles& other) const {
        return paused == other.paused && status == other.status;
    }
};
static ToolSetupFiles readToolSetupFiles() {
    namespace fs = std::filesystem;
    const fs::path root = chudware::platform::managedToolsRoot();
    ToolSetupFiles files;
    std::error_code ec;
    files.paused = fs::exists(root / "setup-off", ec);
    std::ifstream in(root / "setup-status.json", std::ios::binary);
    nlohmann::json status = nlohmann::json::parse(in, nullptr, false);
    // A missing or half-written file stays null: a discarded value never compares equal, and
    // every read would then count as a change.
    if (!status.is_discarded()) files.status = std::move(status);
    return files;
}

// The process that installs the helper programs writes the status file; the chip says what is
// being fetched, and a click pauses or resumes it through the marker file that process watches.
static void drawToolSetupChip(AppState& st) {
    namespace fs = std::filesystem;
    static core::BackgroundRead<ToolSetupFiles> onDisk(readToolSetupFiles, std::chrono::seconds(1),
                                                       anim::wakeLoop);
    static std::shared_ptr<const ToolSetupFiles> shown;
    static double nextText = 0.0;
    static std::string text, details;
    static bool paused = false;
    static std::string step;
    const double now = ImGui::GetTime();
    const std::shared_ptr<const ToolSetupFiles> files = onDisk.get();
    // The text also depends on the status file's age, so it is rebuilt once a second as well.
    if (files && (files != shown || now >= nextText)) {
        shown = files;
        nextText = now + 1.0;
        text.clear();
        details.clear();
        paused = files->paused;
        const nlohmann::json& status = files->status;
        if (status.is_object()) {
            const std::string state = status.value("state", "");
            const std::string current = state + std::to_string(status.value("number", 0));
            if (!step.empty() && current != step) ++st.toolSetupSteps;
            step = current;
            const double age = std::chrono::duration<double>(
                std::chrono::system_clock::now().time_since_epoch()).count() - status.value("updated", 0.0);
            if (paused && (state == "installing" || state == "paused")) {
                text = "Setup paused";
                details = "Some features need programs that are not installed yet.\nClick to go on.";
            } else if (state == "installing" && age < 1800.0) {
                anim::requestFramesAt(1.0f);
                const double total = status.value("total", 0.0);
                const int percent = total > 0 ? static_cast<int>(status.value("received", 0.0) * 100.0 / total) : 0;
                const std::string title = status.value("title", "");
                text = "Setting up " + title + (percent < 100 ? " " + std::to_string(percent) + "%" : "");
                details = "Chudware is downloading " + title + " from its official site (" +
                          std::to_string(status.value("number", 1)) + " of " +
                          std::to_string(status.value("count", 1)) +
                          "). You can keep working.\nClick to pause.";
            } else if (state == "incomplete") {
                text = "Setup continues at the next start";
                const nlohmann::json failed = status.value("failed", nlohmann::json::object());
                for (const auto& [title, reason] : failed.items())
                    details += title + ": " + (reason.is_string() ? reason.get<std::string>() : "") + "\n";
                details += "Chudware tries again by itself.";
            }
        }
    }
    if (text.empty()) return;
    const auto& pal = ui::palette;
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(pal.consoleDim[0], pal.consoleDim[1], pal.consoleDim[2], 1), "|  %s",
                       text.c_str());
    if (!ImGui::IsItemHovered()) return;
    ImGui::SetTooltip("%s", details.c_str());
    if (text == "Setup continues at the next start" || !ImGui::IsItemClicked()) return;
    const fs::path marker = chudware::platform::managedToolsRoot() / "setup-off";
    std::error_code ec;
    if (paused) fs::remove(marker, ec);
    else std::ofstream(marker).flush();
    onDisk.refresh();
}
#endif

void drawStatusBar(AppState& st, ImGuiViewport* vp, float statusH, bool busy,
                   ImGuiWindowFlags hostFlags) {
    // ---------- status bar (state + live agent phase left, provider/model right) ----------
    ImGui::SetNextWindowPos(ImVec2(vp->Pos.x, vp->Pos.y + vp->Size.y - statusH));
    ImGui::SetNextWindowSize(ImVec2(vp->Size.x, statusH));
    ImGui::SetNextWindowViewport(vp->ID);
    float dpiS = ui::uiScale;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dpiS, 4.0f * dpiS));
    const auto& pal = ui::palette;
    ImGui::PushStyleColor(ImGuiCol_WindowBg,
        ImVec4(pal.statusBg[0], pal.statusBg[1], pal.statusBg[2], pal.statusBg[3]));
    ImGui::Begin("##StatusBar", nullptr, hostFlags);
    ImVec4 sc = st.statusKind == 2
              ? ImVec4(pal.statusErr[0], pal.statusErr[1], pal.statusErr[2], 1)
              : st.statusKind == 1
              ? ImVec4(pal.statusWarn[0], pal.statusWarn[1], pal.statusWarn[2], 1)
              : ImVec4(pal.statusOk[0], pal.statusOk[1], pal.statusOk[2], 1);
    ImVec2 dp0 = ImGui::GetCursorScreenPos();
    float dr = ImGui::GetFontSize() * 0.24f;
    if (busy) {  // pulse while a job runs
        anim::requestFramesAt(30.0f);
        sc.w = 0.45f + 0.55f * (0.5f + 0.5f * std::sin((float)ImGui::GetTime() * 5.0f));
    }
    ImGui::GetWindowDrawList()->AddCircleFilled(
        ImVec2(dp0.x + dr + 1, dp0.y + ImGui::GetTextLineHeight() * 0.55f), dr,
        ImGui::ColorConvertFloat4ToU32(sc));
    sc.w = 1.0f;
    ImGui::Dummy(ImVec2(dr * 2 + ui::metrics::px(8), 0));
    ImGui::SameLine();
    featureTreeTickOpenProgress(st);
    const std::string statusText = sbEllipsize(st.status, std::max(1.0f, vp->Size.x * 0.30f));
    ImGui::TextColored(sc, "%s", statusText.c_str());
    if (statusText != st.status && ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", st.status.c_str());
    // [workspace-tabs seam] Active workspace context right after the app state — the title-bar
    // tabs write st.activeWorkspace; this keeps the bottom-left readout in sync with them.
    {
        int wsIdx = (int)st.activeWorkspace;
        if (wsIdx >= 0 && wsIdx < (int)(sizeof(kWsName) / sizeof(kWsName[0]))) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(pal.consoleDim[0], pal.consoleDim[1], pal.consoleDim[2], 1),
                               "|  %s", kWsName[wsIdx]);
        }
    }
    // Opening already has its own elapsed-time status. Do not describe the same
    // in-flight operation as a rebuild, or infer progress from the previous build.
    const bool opening = st.status.rfind("Opening ", 0) == 0 ||
                         st.status.rfind("Loading mesh for ", 0) == 0;
    std::string work;
    bool workIsStartup = false;
    bool workUsesLivePhase = false;
    if (st.setupRunning.load() || st.workerBootPending || !st.startupPhase.empty()) {
        workIsStartup = true;
        if (st.setupRunning.load()) work = "Provisioning runtime\xe2\x80\xa6";
        else if (!st.startupPhase.empty()) work = st.startupPhase;
        else work = "Starting engine\xe2\x80\xa6";
    } else if (st.rebuildsInFlight > 0 && !opening) {
        const std::string& lp = st.livePhase;
        if (lp.rfind("Refresh", 0) == 0 || lp.rfind("Rebuilding", 0) == 0 ||
            lp.rfind("Solving", 0) == 0 || lp.find("rebuild") != std::string::npos ||
            lp.find("model") != std::string::npos) {
            work = lp;
            workUsesLivePhase = true;
        } else {
            work = "Rebuilding\xe2\x80\xa6";
            if (st.rebuildsInFlight > 1)
                work += " (" + std::to_string(st.rebuildsInFlight) + " operations)";
        }
    }
    if (!work.empty()) {
        ImGui::SameLine();
        const float* role = workIsStartup ? pal.statusWarn : pal.consoleDim;
        const std::string shown = sbEllipsize(work, std::max(1.0f, vp->Size.x * 0.25f));
        ImGui::TextColored(ImVec4(role[0], role[1], role[2], 1), "|  %s", shown.c_str());
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s\n%s", work.c_str(),
                workIsStartup ? "Modeling tools unlock when the engine is ready."
                              : "The viewport may lag until the operation completes.");
    }
#ifndef __EMSCRIPTEN__
    drawToolSetupChip(st);
#endif
    // Embedded PLM control: current item's revision/lifecycle + a checkpoint/release popover,
    // reachable from every workspace (no-op in the PLM workspace and without a project).
    ui::drawPlmQuickChip(st);
    // C18: while editing a sketch, show "Under/Fully/Over Defined + DOF" tinted by status.
    if (auto* sk = st.sketchMode) {
        if (sk->active()) {
            std::string sl = sk->statusLine();
            if (!sl.empty()) {
                ImGui::SameLine();
                const float* role = sl.rfind("Over", 0) == 0 ? pal.statusErr
                                  : sl.rfind("Fully", 0) == 0 ? pal.statusOk : pal.sketchUnder;
                ImGui::TextColored(ImVec4(role[0], role[1], role[2], 1), "|  %s", sl.c_str());
            }
        }
    }
    // 3D sketch: same Under/Fully/Over Defined + DOF readout while the 3D sketcher is active.
    if (auto* sk3 = st.sketch3dMode) {
        if (sk3->active()) {
            std::string sl = sk3->statusLine();
            if (!sl.empty()) {
                ImGui::SameLine();
                const float* role = sl.rfind("Over", 0) == 0 ? pal.statusErr
                                  : sl.rfind("Fully", 0) == 0 ? pal.statusOk : pal.sketchUnder;
                ImGui::TextColored(ImVec4(role[0], role[1], role[2], 1), "|  %s", sl.c_str());
            }
        }
    }
    // H2: sticky daemon-unreachable chip — one persistent notice while hostd is
    // down (engine_events sets st.daemonUnreachable). Not a toast storm: the chip
    // stays until reconnect clears the flag. A draining hostd that refuses this client
    // (st.daemonDrainNotice) is named on the same chip, with its reason in the tooltip.
    if (st.daemonUnreachable) {
        ImGui::SameLine();
        const bool draining = !st.daemonDrainNotice.empty();
        const char* chip = draining ? "Engine daemon draining \xe2\x80\x94 waiting"
                                    : "Engine daemon unreachable \xe2\x80\x94 retrying";
        const float box = ImGui::GetTextLineHeight();
        const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
        ImVec2 tsz = ImGui::CalcTextSize(chip);
        ImVec2 cp  = ImGui::GetCursorScreenPos();
        const float px = 10.0f * dpiS, py = 2.5f * dpiS;
        ui::glassBackground(ImGui::GetWindowDrawList(),
                            ImVec2(cp.x - px * 0.5f, cp.y - py),
                            ImVec2(cp.x + box + gap + tsz.x + px, cp.y + tsz.y + py),
                            (tsz.y + py * 2.0f) * 0.5f / dpiS);
        float pulse = 0.75f + 0.25f * std::sin(static_cast<float>(ImGui::GetTime()) * 4.0f);
        ImGui::BeginGroup();
        ui::busyLabel(chip, ImGui::ColorConvertFloat4ToU32(
                                ImVec4(pal.statusWarn[0], pal.statusWarn[1],
                                       pal.statusWarn[2], pulse)));
        ImGui::EndGroup();
        if (ImGui::IsItemHovered()) {
            if (draining)
                ImGui::SetTooltip(
                    "%s\nChudware connects when the draining daemon exits.\n"
                    "It does not start a private engine. Agent and shared documents\n"
                    "appear when it connects.",
                    st.daemonDrainNotice.c_str());
            else
                ImGui::SetTooltip(
                    "The engine host daemon (chudware-hostd) is not reachable.\n"
                    "Chudware will keep retrying (1s, 2s, 5s, then every 10s).\n"
                    "Agent/shared docs reappear automatically on reconnect.");
        }
    }
#ifndef __EMSCRIPTEN__
    {
        const auto update = chudware::update::globalUpdater().snapshot();
        std::string label;
        if (update.state == chudware::update::State::Available ||
            update.state == chudware::update::State::ManualDownload)
            label = "Update available \xe2\x80\x94 " + update.version;
        else if (update.state == chudware::update::State::Staged)
            label = "Restart to update \xe2\x80\x94 " + update.version;
        else if (update.state == chudware::update::State::Downloading)
            label = "Downloading update \xe2\x80\x94 " + update.version;
        if (!label.empty()) {
            ImGui::SameLine();
            ImGui::PushStyleColor(
                ImGuiCol_Text,
                ImVec4(pal.statusWarn[0], pal.statusWarn[1], pal.statusWarn[2], 1));
            const bool clicked =
                ImGui::SmallButton((label + "##desktop_update").c_str());
            ImGui::PopStyleColor();
            if (clicked && !update.downloadUrl.empty())
                ui::openExternalHttpUrl(update.downloadUrl);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "%s%s",
                    update.message.c_str(),
                    update.downloadUrl.empty() ? "" : "\nClick to open the download page.");
            }
        }
    }
#endif
    if (busy && !st.livePhase.empty() && !workUsesLivePhase) {
        ImGui::SameLine();
        // Live-phase progress chip on a frosted-glass pill so the running-job readout matches the
        // app-wide glass family (the dim text stays legible on glassBg in both themes).
        std::string phase = std::string("|  ") + st.livePhase;
        // A long phase is elided to leave the right cluster room for at least its units token;
        // unbounded it ran off the window and pushed the whole cluster out of view.
        const float reserve = ImGui::CalcTextSize("MMGS").x + 48.0f * dpiS;
        const float room = ImGui::GetWindowWidth() - ImGui::GetCursorPosX() - reserve;
        if (ImGui::CalcTextSize(phase.c_str()).x > room)
            phase = sbEllipsize(phase, std::max(1.0f, room));
        ImVec2 tsz = ImGui::CalcTextSize(phase.c_str());
        ImVec2 cp  = ImGui::GetCursorScreenPos();
        const float px = 8.0f * dpiS, py = 2.5f * dpiS;
        ui::glassBackground(ImGui::GetWindowDrawList(),
                            ImVec2(cp.x - px * 0.5f, cp.y - py),
                            ImVec2(cp.x + tsz.x + px, cp.y + tsz.y + py),
                            (tsz.y + py * 2.0f) * 0.5f / dpiS);
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(pal.consoleDim[0], pal.consoleDim[1], pal.consoleDim[2], 1));
        ImGui::TextUnformatted(phase.c_str());
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered() && phase.size() < st.livePhase.size() + 3)
            ImGui::SetTooltip("%s", st.livePhase.c_str());
    }
    // ---- Simulation progress chip (BOTTOM-LEFT, visible while a FEA/CFD solve runs) --------
    // Shows: animated spinner | human stage label (shared simStageLabel: the same text as the
    // study footer, never a raw stage id or developer log line) | elapsed seconds. This chip is
    // the ONE place the status bar reports a running solve (the right cluster's Simulate token
    // stays quiet while it shows). Uses the same glass-background pill as the agent livePhase
    // chip above so the two styles are consistent. The text pulses slightly so it is obviously
    // alive even when stage is stuck on "Solving" for a long static analysis.
    static const bool simForce = std::getenv("CHUDWARE_SIMPROG") != nullptr;  // headless smoke: force the chip
    const bool simChip = (st.simClient && st.simClient->busy()) || simForce;
    if (simChip) {
        const bool live = st.simClient && st.simClient->busy();
        std::string stg = live ? st.simClient->stage() : std::string("solve");
        std::string lg  = live ? st.simClient->recentLog()
                               : std::string("assembling stiffness matrix (12,480 nodes)");
        float elapsed   = live ? st.simClient->elapsedSeconds() : 7.0f;
        std::string chip = "Simulation \xc2\xb7 " + simStageLabel(stg, lg) + " \xc2\xb7 " +
                           std::to_string(static_cast<int>(elapsed)) + " s";
        ImGui::SameLine();
        const float box = ImGui::GetTextLineHeight();
        const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
        ImVec2 tsz = ImGui::CalcTextSize(chip.c_str());
        ImVec2 cp  = ImGui::GetCursorScreenPos();
        const float px = 10.0f * dpiS, py = 2.5f * dpiS;
        ui::glassBackground(ImGui::GetWindowDrawList(),
                            ImVec2(cp.x - px * 0.5f, cp.y - py),
                            ImVec2(cp.x + box + gap + tsz.x + px, cp.y + tsz.y + py),
                            (tsz.y + py * 2.0f) * 0.5f / dpiS);
        // Pulse mark and text on the same beat so the chip is obviously alive even during a
        // long quiet stage.
        float pulse = 0.80f + 0.20f * std::sin(static_cast<float>(ImGui::GetTime()) * 3.0f);
        // Grouped so the click target still spans the whole pill, mark included.
        ImGui::BeginGroup();
        ui::busyLabel(chip.c_str(), ImGui::ColorConvertFloat4ToU32(
                                        ImVec4(pal.statusOk[0], pal.statusOk[1],
                                               pal.statusOk[2], pulse)));
        ImGui::EndGroup();
        // Clicking the progress chip navigates to the Simulation tab so the user can
        // watch progress or cancel without hunting for the panel.
        if (ImGui::IsItemClicked()) {
            st.leftPaneTab = AppState::LP_Simulation;
            st.ribbonTab   = AppState::RT_Simulation;
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Click to focus the Simulation pane");
    }
    // ---- Simulation display-budget + setup-advisor readout ----------------------------------
    // Honest disclosure while the Simulate workspace is up. Cached preview / flow-line geometry
    // is decimated to a fixed display budget, so the viewport can be showing a fraction of the
    // real mesh; say which fraction instead of letting it read as the whole thing. The advisor
    // token reports whether the OPTIONAL setup advisor was applied to the selected study — it
    // says nothing about which solver ran, and it is absent whenever no advisor envelope came
    // back (which is the normal case).
    if (st.inSimulation() && st.simManager) {
        const std::string lod = st.simManager->previewLodStatus();
        if (!lod.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(
                ImVec4(pal.statusWarn[0], pal.statusWarn[1], pal.statusWarn[2], 1),
                "|  %s", lod.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Sim overlay geometry is decimated to a fixed display budget.\n"
                    "The solve and the saved result always use the full data.");
        }
        const std::string adv = st.simManager->advisorStatusLine();
        if (!adv.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(
                ImVec4(pal.consoleDim[0], pal.consoleDim[1], pal.consoleDim[2], 1),
                "|  %s", adv.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(
                    "Setup advisor state for the selected study.\n"
                    "The advisor only proposes mesh sizing, element order and adaptation.\n"
                    "It does not choose or perform the solve.");
        }
    }
    // W5C: pick / selection label (e.g. "Face 12 of Body1") — shown when not editing a sketch
    // (a sketch shows its DOF status instead). The label is maintained on hover/selection change.
    if (!(st.sketchMode && st.sketchMode->active()) && !st.pickStatus.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(pal.consoleDim[0], pal.consoleDim[1], pal.consoleDim[2], 1),
                           "|  %s", st.pickStatus.c_str());
    }
    // The left chip flow above and the right cluster below are two independent layout passes:
    // the cluster is placed at an absolute X, so it has to be told where the chips actually
    // ended or it overprints them. SameLine() parks the cursor on the flow's real end (ImGui
    // tracks it per-window, so hover tooltips cannot corrupt the reading).
    ImGui::SameLine();
    const float leftEndX = ImGui::GetCursorPosX();
    // ---- right cluster (SolidWorks order): view-style | units | editing-mode | provider/model ----
    // C24: SW shows the unit system ("MMGS"/"IPS") and "Editing Part"/"Editing Assembly" near the
    // right edge of the status bar; we mirror that, with the provider/model summary furthest right
    // (click anywhere on it to open Settings).
    bool isAsm = false;
    {
        const auto& tr = st.docMirror.tree();
        if (tr.is_object()) {
            auto it = tr.find("schema");
            isAsm = (it != tr.end() && it->is_string() &&
                     it->get<std::string>() == "aicad.asm/1");
        }
    }
    // Provider + model exactly as the composer's model chip resolves them (ui::chatModelSummary):
    // when the composer follows the model assignments, the fixed chat assignment is what runs, so
    // naming the picked model here would contradict the chip.
    const ui::ChatModelSummary chatModel = ui::chatModelSummary(st);
    // A plan indicator appears ONLY when planning actually constrains the agent: the composer is
    // in Plan mode (read-only drafting, nothing changes) or Autonomy requires a plan before any
    // action. Advisory preferences gate nothing and are not status.
    std::string planTxt;
    if (normalizeCopilotMode(st.aiInteraction) == (int)CopilotMode::Plan)
        planTxt = "   \xc2\xb7  Plan mode";
    else if (st.settings.planPreference == 3)
        planTxt = "   \xc2\xb7  Plans before acting";
    const std::string& provName = chatModel.provider;
    const std::string& modelName = chatModel.model;
    std::string ptxt = (provName.empty() ? modelName : provName + "  /  " + modelName) + planTxt;
    // C24: the unit-system cluster mirrors SolidWorks — it shows MMGS / IPS and clicking it
    // toggles the active document unit system, reformatting every dimension display app-wide.
    const char* unitsTxt = st.ips() ? "IPS" : "MMGS";
    // Unsaved-changes marker: mirror the active tab's dirty asterisk next to the editing mode so
    // the save state is readable without looking up at the tab strip.
    const bool docDirty = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size() &&
                          st.docTabs[st.activeTab].dirty;
    std::string editStr = st.docMirror.hasDoc()
                        ? std::string(isAsm ? "Editing Assembly" : "Editing Part") +
                              (docDirty ? " *" : "")
                        : std::string();
    // [workspace-tabs seam] Per-workspace live token, leftmost in the right cluster. Kept small
    // and quiet; degrades gracefully when idle (Simulate shows "Solver idle", Parts Library shows
    // the pending/running download-queue count). Workspaces with no cheap live source
    // (Manufacture CAM post state lives in the panel, not AppState) show nothing.
    std::string wsTok;
    bool wsTokLive = false;   // true => tint statusOk (something is actively running)
    switch (st.activeWorkspace) {
        case AppState::Workspace::Simulate:
            // A running solve is reported once, by the bottom-left progress chip; this token
            // only says the solver is idle.
            if (!simChip) wsTok = "Solver idle";
            break;
        case AppState::Workspace::PartsLibrary: {
            int n = 0;
            for (const auto& job : parts::S().queue)
                if (job.status == "pending" || job.status == "running") ++n;
            wsTok = "Downloads: " + std::to_string(n);
            wsTokLive = n > 0;
            break;
        }
        default: break;
    }
    // W5C: current display style (mirrors viewport_panel's DisplayStyle order: 0=Shaded
    // 1=ShadedEdges 2=HLR 3=HLV 4=Wireframe). Shown only when a document is open.
    static const char* kViewStyle[] = {"Shaded", "Shaded + Edges", "Hidden Lines",
                                        "Hidden Visible", "Wireframe"};
    const char* vsTxt = st.docMirror.hasDoc()
        ? kViewStyle[(st.displayStyle >= 0 && st.displayStyle < 5) ? st.displayStyle : 1] : "";
    const std::string sep = "    |    ";
    const float sepw = ImGui::CalcTextSize(sep.c_str()).x;
    // ---- collision-safe placement -------------------------------------------------------
    // The cluster's preferred X is flush right, but it is only honoured while it clears the
    // left flow. When it does not, the cluster sheds its lowest-value tokens first — model id,
    // then the whole provider link, the workspace token and the units — so that "Editing Part"
    // and the display style are the last things standing, and elides those two only as a final
    // resort. Nothing is ever drawn on top of the chips.
    enum class RTokKind { Ws, Vs, Units, Edit, Prov };
    struct RTok { RTokKind kind; std::string text; std::string full; };
    const float padR   = 16.0f * dpiS;
    const float gapL   = 12.0f * dpiS;   // minimum breathing room between the two flows
    const float winW   = ImGui::GetWindowWidth();
    const float budget = std::max(0.0f, winW - padR - (leftEndX + gapL));

    std::vector<RTok> toks;
    auto clusterW = [&]() {
        float w = 0.0f;
        for (std::size_t i = 0; i < toks.size(); ++i) {
            if (i) w += sepw;
            w += ImGui::CalcTextSize(toks[i].text.c_str()).x;
        }
        return w;
    };
    bool showWs = !wsTok.empty(), showVs = vsTxt[0] != 0, showUnits = true,
         showEdit = !editStr.empty(), showProv = true, showModel = true;
    // Provider without the model id: the shortest form that still names where completions go.
    const std::string provShort = (provName.empty() ? modelName : provName) + planTxt;
    auto rebuild = [&]() {
        toks.clear();
        if (showWs)    toks.push_back({RTokKind::Ws,    wsTok,    wsTok});
        if (showVs)    toks.push_back({RTokKind::Vs,    vsTxt,    vsTxt});
        if (showUnits) toks.push_back({RTokKind::Units, unitsTxt, unitsTxt});
        if (showEdit)  toks.push_back({RTokKind::Edit,  editStr,  editStr});
        if (showProv)  toks.push_back({RTokKind::Prov,  showModel ? ptxt : provShort, ptxt});
    };
    rebuild();
    if (clusterW() > budget) { showModel = false; rebuild(); }
    if (clusterW() > budget) { showProv  = false; rebuild(); }
    if (clusterW() > budget) { showWs    = false; rebuild(); }
    if (clusterW() > budget) { showUnits = false; rebuild(); }
    if (clusterW() > budget && showVs) {
        const float editW = showEdit ? ImGui::CalcTextSize(editStr.c_str()).x + sepw : 0.0f;
        if (budget - editW <= 0.0f) { showVs = false; rebuild(); }
        else {
            const std::string cut = sbEllipsize(vsTxt, budget - editW);
            for (auto& t : toks) if (t.kind == RTokKind::Vs) t.text = cut;
        }
    }
    if (clusterW() > budget && showEdit) {
        if (budget <= 0.0f) { showEdit = false; rebuild(); }
        else {
            const std::string cut = sbEllipsize(editStr, budget);
            for (auto& t : toks) if (t.kind == RTokKind::Edit) t.text = cut;
        }
    }

    if (!toks.empty()) {
        const float rightX = std::max(leftEndX + gapL, winW - clusterW() - padR);
        ImGui::SameLine(rightX);
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(pal.consoleDim[0], pal.consoleDim[1], pal.consoleDim[2], 1));
        for (std::size_t i = 0; i < toks.size(); ++i) {
            const RTok& t = toks[i];
            if (i) {
                ImGui::SameLine(0, 0); ImGui::TextUnformatted(sep.c_str());
                ImGui::SameLine(0, 0);
            }
            switch (t.kind) {
            case RTokKind::Ws:
                // per-workspace live token (leftmost; statusOk tint while something runs)
                if (wsTokLive)
                    ImGui::TextColored(
                        ImVec4(pal.statusOk[0], pal.statusOk[1], pal.statusOk[2], 1),
                        "%s", t.text.c_str());
                else
                    ImGui::TextUnformatted(t.text.c_str());
                break;
            case RTokKind::Units:
                // its own clickable item so it toggles independently of the provider link
                ImGui::TextUnformatted(t.text.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    ImGui::SetTooltip("Document units: %s — click to switch to %s\n"
                                      "(lengths reformat everywhere; angles stay in degrees)",
                                      st.ips() ? "IPS (inch)" : "MMGS (millimeter)",
                                      st.ips() ? "MMGS" : "IPS");
                }
                if (ImGui::IsItemClicked()) {
                    st.toggleUnits();
                    saveSettings(st.settings);  // persist the choice immediately
                    st.addLog(std::string("[units] switched to ") +
                              (st.ips() ? "IPS" : "MMGS"));
                }
                break;
            case RTokKind::Prov:
                // provider/model token: clicking opens Settings (unchanged behavior)
                ImGui::TextUnformatted(t.text.c_str());
                if (ImGui::IsItemHovered()) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    if (t.text != t.full)
                        ImGui::SetTooltip("%s\nAI provider & agent settings", t.full.c_str());
                    else
                        ImGui::SetTooltip("AI provider & agent settings");
                }
                if (ImGui::IsItemClicked()) st.openSettings = true;
                break;
            default:
                // view-style / editing-mode: read-only labels, tooltipped when shortened
                ImGui::TextUnformatted(t.text.c_str());
                if (t.text != t.full && ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", t.full.c_str());
                break;
            }
        }
        ImGui::PopStyleColor();
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
}

}  // namespace ui
