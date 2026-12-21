// PLM Project Hub — full-viewport body for the PLM title-bar tab.
//
// The everyday workflow uses labeled destinations. Secondary views share one
// menu and the same labels remain available when the window is too narrow.
//
// All backend calls are async (st.rpc + per-frame drain) and pass {"path":
// st.plmProjectPath()} — the vault worker methods are path-addressed. No sync
// worker call ever runs in a draw path (GL-thread rule). No git vocabulary in any
// user-facing string (contract §8.1): Project / History / Checkpoint / Release.
#include "plm_workspace.h"
#include "plm_hub.h"
#include "graph_tab.h"
#include "plm_compare.h"
#include "versions_tab.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "ui/file_dialog.h"
#include "ui/icons.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {

PlmHubState g_plmHub;  // shared across the hub page TUs (plm_hub.h)

// ---- shared widgets (used by every page) --------------------------------------
//
// The hub keeps these NAMES — hundreds of call sites across the PLM TUs (and
// feature_tree.cpp) spell their headers, empty states and spinners this way — but
// the painting belongs to ui::kit now, so the Project Hub, the Copilot, Parts and
// Reverse Engineering all draw one header, one empty state and one spinner. What
// survives in each wrapper is only the PLM default the kit deliberately does not
// carry.

// The kit's resting row wash (kit.cpp kRowBaseA). plmRowPill cannot call the kit's
// row painter at all (see below), so it mirrors the one number that sets the look.
constexpr float kPlmRowWashA = 0.16f;
// Hub empty states own a whole page, so they sit a third of the way down the pane
// instead of hugging its top edge.
constexpr float kPlmEmptyDropFrac = 0.30f;
// A superseded revision is the neutral tone held back — present, no longer current.
constexpr float kSupersededDimA = 0.62f;

// The kit's chip height (kit.cpp chipGeom: one text line plus U(0.5) top and bottom).
// Needed to centre a pill inside a frame-height row; the kit exposes the corner
// radius but not the height.
inline float kPlmChipH() {
    return ImGui::GetTextLineHeight() + ui::metrics::U(1.0f);
}

void plmRowPill(bool sel, float rows) {
    // Background ONLY: the caller draws the row's content from this same cursor and
    // owns its hit test, so this cannot forward to kit::rowBegin — that reserves the
    // row with its own InvisibleButton and would swallow the caller's clicks. It does
    // take the kit's row geometry and wash, so the hub's pills cannot drift from it.
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + ImGui::GetContentRegionAvail().x,
                    p0.y + ImGui::GetFrameHeight() * rows);
    ui::glassRowBackground(ImGui::GetWindowDrawList(), p0, p1,
                           kit::rowRound() / ui::metrics::scale(), false, sel,
                           kPlmRowWashA);
}

void plmSectionHeader(const char* label, const char* icon) {
    // `first` suppresses the kit's leading section gap: hub headers open glass panels
    // that already carry their own padding, and every caller places the gap above
    // deliberately. Still no underline rule — that decision started here and the kit
    // now carries it app-wide. The kit's headGap under the label replaces the frame
    // padding the old header spent on AlignTextToFramePadding, so the rhythm holds
    // and callers keep adding exactly the gap they want beneath.
    kit::sectionHeader(label, icon, nullptr, -1, /*first=*/true);
}

// Legacy ASCII stand-in art ("[ ]", "(#)", "[ + ]") predates the icon atlas and was
// typed straight into the call sites. The kit draws a real atlas glyph from a NAME,
// so a bracket placeholder resolves to no icon rather than an unknown-name miss.
static const char* plmEmptyIcon(const char* icon) {
    if (!icon || !icon[0]) return nullptr;
    return (icon[0] == '[' || icon[0] == '(') ? nullptr : icon;
}

void plmEmptyState(const char* icon, const char* msg, const char* sub) {
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetContentRegionAvail().y * kPlmEmptyDropFrac));
    kit::emptyState(plmEmptyIcon(icon), msg, sub);
}

void plmSpinner(const char* prefix) {
    kit::spinner(prefix);
}

void plmError(const std::string& msg) {
    kit::inlineStatus(msg.c_str(), kit::Tone::Err);
}

void plmLifecycleBadge(const std::string& lifecycle, const std::string& rev) {
    // Meaning -> colour goes through the kit's tone table, so a released revision
    // reads the same green here, in the feature tree and in the Copilot. Superseded
    // is the neutral tone held back, i.e. "was true, is not any more".
    const bool released   = (lifecycle == "Released");
    const bool superseded = (lifecycle == "Superseded");
    ImGui::PushStyleColor(ImGuiCol_Text,
        kit::toneVec(released ? kit::Tone::Ok : kit::Tone::Neutral,
                     superseded ? kSupersededDimA : 1.0f));
    if (!rev.empty())
        ImGui::Text("%s \xc2\xb7 %s", rev.c_str(), lifecycle.c_str());
    else
        ImGui::Text("%s", lifecycle.c_str());
    ImGui::PopStyleColor();
}

// A short tag for a doc_type / kind, drawn as the app-wide kit pill. The old form
// was bracket text ("[PART]") because the hub had no chip of its own; the kit's pill
// carries the same information with the boundary drawn instead of typed.
void plmDocTypeTag(const std::string& docType, const std::string& kind) {
    struct T { const char* tag; kit::Tone tone; };
    const std::string k = !docType.empty() ? docType : kind;
    T t{"DOC", kit::Tone::Neutral};
    if (k == "part")             t = {"PART", kit::Tone::Accent};
    else if (k == "assembly")    t = {"ASM",  kit::Tone::Accent};
    else if (k == "drawing")     t = {"DWG",  kit::Tone::Accent};
    else if (k == "ecad")        t = {"PCB",  kit::Tone::Accent};
    else if (k == "cam")         t = {"CAM",  kit::Tone::Accent};
    else if (k == "spec")        t = {"SPEC", kit::Tone::Warn};
    else if (k == "report")      t = {"RPT",  kit::Tone::Neutral};
    else if (k == "datasheet")   t = {"DATA", kit::Tone::Neutral};
    else if (k == "spreadsheet") t = {"XLS",  kit::Tone::Neutral};
    else if (k == "dataset")     t = {"CSV",  kit::Tone::Neutral};
    else if (k == "image")       t = {"IMG",  kit::Tone::Neutral};
    else if (k == "sim_study")   t = {"SIM",  kit::Tone::Neutral};
    else if (k == "software")    t = {"CODE", kit::Tone::Accent};
    else if (k == "linked_repo") t = {"LINK", kit::Tone::Accent};
    // Centre the pill in a frame-height row so it sits level with the path text and
    // controls beside it (the pill is shorter than a framed widget).
    const float drop = (ImGui::GetFrameHeight() - kPlmChipH()) * 0.5f;
    if (drop > 0.0f) ImGui::SetCursorPosY(ImGui::GetCursorPosY() + drop);
    kit::chip(t.tag, t.tone);
}

bool plmConfirmAction(const char* id, const char* label, const char* message, const char* confirm) {
    bool accepted = false;
    ImGui::PushID(id);
    if (kit::secondaryButton(label, !g_plmHub.busy)) ImGui::OpenPopup("##confirm");
    if (ImGui::BeginPopup("##confirm")) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + metrics::px(310));
        ImGui::TextUnformatted(message);
        ImGui::PopTextWrapPos();
        kit::gapSection();
        if (kit::secondaryButton("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        if (kit::dangerButton(confirm, !g_plmHub.busy)) {
            accepted = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return accepted;
}

namespace {

struct Destination { PlmPage page; const char* label; const char* help; };
constexpr Destination kMain[] = {
    {PlmPage::Overview, "Overview", "Check project status and save a checkpoint."},
    {PlmPage::Files, "Files", "Open files and choose what to track."},
    {PlmPage::History, "History", "Find a previous version or restore the project."},
    {PlmPage::Releases, "Releases", "Freeze a revision when a design is ready."},
    {PlmPage::Planning, "Planning", "Organize tasks, report issues and set milestones."},
    {PlmPage::Team, "Team", "Connect a shared project and exchange changes."},
};
constexpr Destination kMore[] = {
    {PlmPage::Compare, "Compare", "See the differences between two versions."},
    {PlmPage::Versions, "Version map", "Explore how versions and branches connect."},
    {PlmPage::Graph, "File links", "See which designs depend on each other."},
    {PlmPage::Git, "Source control", "Work with a separate Git repository."},
    {PlmPage::Settings, "Settings", "Choose how your project saves changes."},
};

static void drawTopNav(float availW) {
    auto& page = g_plmHub.page;
    const char* current = nullptr;
    for (const auto& d : kMore) if (page == d.page) current = d.label;
    const auto width = [](const char* label) {
        return ImGui::CalcTextSize(label).x + 2.0f * std::max(kit::padX(), ImGui::GetStyle().FramePadding.x)
               + ImGui::GetStyle().ItemSpacing.x + metrics::px(6);
    };
    float needed = width("More...");
    for (const auto& d : kMain) needed += width(d.label);
    const bool compact = needed + (current ? width(current) : 0.0f) > availW;
    if (!compact) {
        for (const auto& d : kMain) {
            if (page == d.page ? kit::primaryButton(d.label) : kit::secondaryButton(d.label))
                page = d.page;
            kit::itemTooltip(d.help);
            ImGui::SameLine();
        }
    } else {
        for (const auto& d : kMain) if (page == d.page) current = d.label;
    }
    const char* menu = compact ? "Pages..." : "More...";
    if (current ? kit::primaryButton(menu) : kit::secondaryButton(menu))
        ImGui::OpenPopup("##project_pages");
    kit::itemTooltip("Compare versions, explore file links, change settings or start a guided tour.");
    if (current && (width(menu) + width(current)) < availW) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(current);
    }
    if (ImGui::BeginPopup("##project_pages")) {
        auto choice = [&](const Destination& d) {
            if (d.page == PlmPage::Graph && !plmGraphAvailable()) return;
            if (d.page == PlmPage::Versions && !plmVersionsAvailable()) return;
            if (ImGui::MenuItem(d.label, nullptr, page == d.page)) page = d.page;
            kit::itemTooltip(d.help);
        };
        if (compact) {
            for (const auto& d : kMain) choice(d);
            ImGui::Separator();
        }
        for (const auto& d : kMore) choice(d);
        ImGui::Separator();
        if (ImGui::MenuItem("Start guided tour")) plmStartGuidedTour();
        ImGui::EndPopup();
    }
    ImGui::Separator();
}

// ---- guided tour ----------------------------------------------------------------
//
// A kit card walking the basic loop: choose a project -> save a design ->
// checkpoint -> release. Each step reports its REAL observed state ("Done" only
// when the cached hub data shows it happened) and names any unmet prerequisite —
// the tour never pretends a step happened. Next/Back/Skip only navigate.
static bool s_tourOn = false;
static int  s_tourStep = 0;
constexpr int kTourSteps = 4;

static void drawGuidedTour(AppState& st) {
    auto& H = g_plmHub;
    const bool haveProject = !st.plmProjectPath().empty();
    if (haveProject) plmEnsureItems(st);   // the release step reads item lifecycles

    bool released = false;
    for (const auto& it : H.items)
        if (it.lifecycle == "Released") { released = true; break; }
    bool checkpointed = false;
    for (const auto& e : H.overview.recent)
        if (e.kind != "auto") { checkpointed = true; break; }
    const bool haveFiles = haveProject && H.overview.itemsCount > 0;

    struct Step {
        const char* title; const char* icon; const char* teach;
        bool done;
        const char* prereq;   // unmet prerequisite ("" = ready to do now)
    };
    const Step steps[kTourSteps] = {
        {"Choose or create a project", "body_folder",
         "A project is a folder — pick one with the folder button in the title "
         "bar, or reuse a recent project from the opening page.",
         haveProject, ""},
        {"Save or open a design", "open",
         "Open or save a part, assembly or document under the project folder — "
         "it is tracked from then on (see it on the Files page).",
         haveFiles, haveProject ? "" : "Needs a project first."},
        {"Save a checkpoint", "save",
         "A checkpoint records the whole project as a version you can compare "
         "and restore — use the box on the Overview page.",
         haveProject && checkpointed,
         haveFiles ? "" : "Needs a project with a tracked design or document."},
        {"Release", "ok_badge",
         "Releasing stamps the next revision and freezes it; superseded "
         "revisions stay in History.",
         haveProject && released,
         checkpointed ? "" : "Needs a design with recorded history."},
    };
    s_tourStep = std::min(std::max(s_tourStep, 0), kTourSteps - 1);
    const Step& stp = steps[s_tourStep];

    (void)kit::cardBegin("##plm_tour", "Guided tour", "app");
    char cap[32];
    std::snprintf(cap, sizeof(cap), "Step %d of %d", s_tourStep + 1, kTourSteps);
    kit::progressBar((s_tourStep + 1) / (float)kTourSteps, cap);
    kit::sectionHeader(stp.title, stp.icon, nullptr, -1, /*first=*/true);
    kit::dimText(stp.teach);
    if (stp.prereq[0]) kit::inlineStatus(stp.prereq, kit::Tone::Warn);
    kit::chip(stp.done ? "Done" : "Not done yet",
              stp.done ? kit::Tone::Ok : kit::Tone::Neutral, /*dot=*/true);
    // A shortcut to where this step's action actually lives.
    const char* go = nullptr;
    PlmPage goPage = PlmPage::Overview;
    if (s_tourStep == 1) { go = "Go to Files";    goPage = PlmPage::Files; }
    if (s_tourStep == 2) { go = "Go to Overview"; goPage = PlmPage::Overview; }
    if (s_tourStep == 3) { go = "Go to Releases"; goPage = PlmPage::Releases; }
    if (go && haveProject) {
        ImGui::SameLine();
        if (kit::secondaryButton(go)) H.page = goPage;
    }
    kit::gapRow();
    if (kit::secondaryButton("Back", s_tourStep > 0)) --s_tourStep;
    ImGui::SameLine();
    if (s_tourStep + 1 < kTourSteps) {
        if (kit::primaryButton("Next")) ++s_tourStep;
    } else if (kit::primaryButton("Finish")) {
        s_tourOn = false;
        s_tourStep = 0;
    }
    ImGui::SameLine();
    if (kit::secondaryButton("Skip tour")) { s_tourOn = false; s_tourStep = 0; }
    kit::cardEnd();
}

// ---- onboarding (no project resolvable) ---------------------------------------

static void drawOnboarding(AppState& st) {
    const float S = ui::uiScale;
    const bool haveWorkspace = !st.workspaceDir.empty();
    ImGui::Dummy(ImVec2(0.0f, ImGui::GetContentRegionAvail().y * 0.08f));

    // A centred, readable column instead of rows stretched across the whole pane.
    const float availW = ImGui::GetContentRegionAvail().x;
    const float colW = std::min(availW, 560.0f * S);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - colW) * 0.5f);
    ImGui::BeginChild("##plm_onboard", ImVec2(colW, 0));

    kit::sectionHeader("Open a project folder", "body_folder");
    ImGui::TextWrapped("Choose a folder for your designs. Chudware keeps a private history "
                       "inside that folder and reuses any history already there.");
    kit::gapSection();
#ifndef __EMSCRIPTEN__
    if (kit::primaryButton("Choose project folder...")) {
        std::string path = ui::openFolderDialog();
        if (!path.empty()) setActiveProjectDir(st, path);
    }
#endif
    if (haveWorkspace && kit::secondaryButton("Use my workspace folder"))
        setActiveProjectDir(st, st.workspaceDir);

    // Recent projects — one click back into anything opened before.
    if (!st.recentProjects.empty()) {
        kit::sectionHeader("Recent projects", "history");
        std::string activate;   // applied after the loop: activation reorders the list
        for (const auto& p : st.recentProjects) {
            std::string name = p;
            while (!name.empty() && (name.back() == '/' || name.back() == '\\'))
                name.pop_back();
            const size_t cut = name.find_last_of("/\\");
            if (cut != std::string::npos) name = name.substr(cut + 1);
            kit::RowStyle rs;
            rs.icon = "body_folder";
            rs.secondary = p.c_str();
            ImGui::PushID(p.c_str());
            if (kit::row("##recent_proj", name.c_str(), rs)) activate = p;
            ImGui::PopID();
        }
        if (!activate.empty()) setActiveProjectDir(st, activate);
    }

    kit::gapSection();
    if (kit::secondaryButton("Start the guided tour")) {
        s_tourOn = true;
        s_tourStep = 0;
    }
    ImGui::EndChild();
}

} // anonymous namespace

// ---- public entry point -------------------------------------------------------

void plmSelectGitPage() { g_plmHub.page = PlmPage::Git; }
void plmSelectPlanningPage() { g_plmHub.page = PlmPage::Planning; }
void plmSelectTeamPage() { g_plmHub.page = PlmPage::Team; }
void plmSelectOverviewPage() { g_plmHub.page = PlmPage::Overview; }
void plmSelectFilesPage() { g_plmHub.page = PlmPage::Files; }
void plmSelectHistoryPage() { g_plmHub.page = PlmPage::History; }
void plmSelectGraphPage() { g_plmHub.page = PlmPage::Graph; }
void plmSelectVersionsPage() { g_plmHub.page = PlmPage::Versions; }
void plmSelectComparePage() { g_plmHub.page = PlmPage::Compare; }
void plmSelectReleasesPage() { g_plmHub.page = PlmPage::Releases; }

void plmStartGuidedTour() {
    s_tourOn = true;
    s_tourStep = 0;
}

// Whatever page is showing, is it still waiting on data? Only the fetches that
// gate visible content count — this is the headless capture's "settled" signal.
bool plmBusy() {
    const PlmHubState& H = g_plmHub;
    if (H.itemsLoading || H.histLoading || H.versionsGraph.loading || H.outsideLoading) return true;
    switch (H.page) {
        case PlmPage::Overview: return H.ovLoading;
        case PlmPage::Planning:
        case PlmPage::Issues:   return H.planLoading;
        case PlmPage::Files:
        case PlmPage::Releases: return H.itemsLoading;
        case PlmPage::History:  return H.histLoading || H.itemsLoading;
        case PlmPage::Git:      return H.gitLoading || H.gitDetailsLoading;
        case PlmPage::Team:     return H.teamLoading;
        case PlmPage::Compare:  return plmCompareBusy();
        case PlmPage::Versions: return H.versionsGraph.loading;
        default:                return false;
    }
}

void drawPlmWorkspace(AppState& st) {
    const float S = ui::uiScale;

    if (!st.workerStarted) {
        plmEmptyState("warning_badge", "Project history unavailable",
                      "The Chudware service is not running.");
        return;
    }

    // Follow the resolved project folder; a change resets all caches.
    std::string proj = st.plmProjectPath();
    if (proj != g_plmHub.projectDir) {
        g_plmHub.projectDir = proj;
        g_plmHub.selectedItem.clear();
        g_plmHub.selectedEntry.clear();
        g_plmHub.histItemFilter.clear();
        g_plmHub.histAuthorFilter.clear();
        g_plmHub.histScope = g_plmHub.histActor = 0;
        g_plmHub.trackPath[0] = g_plmHub.checkpointMsg[0] = '\0';
        g_plmHub.linkUrl[0] = g_plmHub.linkName[0] = g_plmHub.linkCheckout[0] = '\0';
        g_plmHub.newTaskTitle[0] = g_plmHub.newIssueTitle[0] = '\0';
        g_plmHub.gitCommitMsg[0] = g_plmHub.prefixBuf[0] = '\0';
        g_plmHub.msEditId.clear();
        g_plmHub.wuTarget.clear();
        g_plmHub.actionOk.clear();
        g_plmHub.actionErr.clear();
        g_plmHub.outsideLoading = false;
        g_plmHub.outsideErr.clear();
        plmInvalidate();
        plmGraphOnProjectChanged();
        plmVersionsOnProjectChanged();
    }
    // The guided tour rides above whatever the workspace shows — including the
    // onboarding page, where its first step (choose a project) happens.
    if (s_tourOn) {
        const float TM = 10.0f * S;
        ImGui::Dummy(ImVec2(0, 3 * S));
        ImGui::Indent(TM);
        ImGui::BeginChild("##plm_tour_band", ImVec2(-TM, 0),
                          ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoScrollWithMouse);
        drawGuidedTour(st);
        ImGui::EndChild();
        ImGui::Unindent(TM);
    }
    if (proj.empty()) { drawOnboarding(st); return; }

    // If an optional RPC is gone, fall back to Overview.
    if ((g_plmHub.page == PlmPage::Graph && !plmGraphAvailable()) ||
        (g_plmHub.page == PlmPage::Versions && !plmVersionsAvailable()))
        g_plmHub.page = PlmPage::Overview;

    plmEnsureOverview(st);   // records changes made outside Chudware when binding a project

    // Outer margin so neither the nav nor the page hugs the main window border.
    const float M = 10.0f * S;
    ImGui::Dummy(ImVec2(0, 3 * S));  // tighter top margin — nav sits closer to the box top
    ImGui::Indent(M);                // left margin

    // Horizontal PROJECT nav above the page views (was a left side rail). It gets
    // the same right margin the page body keeps (-M below) so it never runs past it.
    drawTopNav(ImGui::GetContentRegionAvail().x - M);
    ImGui::Dummy(ImVec2(0, 2 * S));  // tighter gap between nav and page body
    if (g_plmHub.outsideLoading)
        kit::spinner("Recording outside changes");
    kit::inlineStatus(g_plmHub.outsideErr.c_str(), kit::Tone::Warn);

    // One generous, uniform content margin for every page body — so the Overview,
    // Planning band, Team & Sync and the board all share the same left edge instead
    // of each element hugging the border by a different amount.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * S, 6 * S));
    // -M width/height leaves a matching right + bottom margin from the window edge.
    ImGui::PushID(proj.c_str());
    ImGui::PushID(static_cast<int>(g_plmHub.page));
    ImGui::BeginChild("##plm_page", ImVec2(-M, -M), ImGuiChildFlags_None);
    ImGui::PopStyleVar();
    switch (g_plmHub.page) {
        case PlmPage::Overview: plmDrawOverviewPage(st); break;
        case PlmPage::History:  plmDrawHistoryPage(st); break;
        case PlmPage::Files:    plmDrawFilesPage(st);    break;
        case PlmPage::Versions: plmDrawVersionsPage(st); break;
        case PlmPage::Compare:  plmDrawComparePage(st);  break;
        case PlmPage::Releases: plmDrawReleasesPage(st); break;
        case PlmPage::Planning: plmDrawPlanningPage(st); break;
        case PlmPage::Issues:   plmDrawIssuesPage(st);   break;
        case PlmPage::Team:     plmDrawTeamPage(st);     break;
        case PlmPage::Git:      plmDrawGitPage(st);      break;
        case PlmPage::Graph:    plmDrawGraphPage(st);    break;
        case PlmPage::Settings: plmDrawSettingsPage(st); break;
    }
    // Once the visible page's own fetches have landed, warm the Graph page in
    // the background so switching to it shows the graph instead of a spinner.
    if (g_plmHub.page != PlmPage::Graph && plmGraphAvailable() && !plmBusy())
        plmGraphPrefetch(st);
    ImGui::EndChild();
    ImGui::PopID();
    ImGui::PopID();
    ImGui::Unindent(M);
}

}  // namespace ui
