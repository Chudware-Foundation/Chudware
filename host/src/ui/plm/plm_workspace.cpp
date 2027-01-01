// PLM Project Hub — full-viewport body for the PLM title-bar tab.
//
// A sidebar names every page, grouped by what it is for, and keeps just the icons when the
// pane is narrow. The shell draws each page's title and one line of help.
//
// All backend calls are async (st.rpc + per-frame drain) and pass {"path":
// st.plmProjectPath()} — the vault worker methods are path-addressed. No sync
// worker call ever runs in a draw path (GL-thread rule). No git vocabulary in any
// user-facing string (contract §8.1): Project / History / Checkpoint / Release.
#include "plm_workspace.h"
#include "plm_hub.h"
#include "graph_tab.h"
#include "graph_thumbs.h"
#include "plm_compare.h"
#include "plm_ui.h"
#include "history_graph.h"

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

struct Destination { PlmPage page; const char* label; const char* icon; const char* help; };
struct NavGroup { const char* label; const Destination* items; int count; };

constexpr Destination kNavHome[] = {
    {PlmPage::Overview, "Home", "app", "Where the project stands and what to do next."},
};
constexpr Destination kNavDesign[] = {
    {PlmPage::Files, "Files", "body_folder", "Every design and document in this project."},
    {PlmPage::Graph, "Product map", "isolate", "See which designs are built from which others."},
    {PlmPage::History, "History", "history", "Look back at earlier versions and restore one."},
    {PlmPage::Releases, "Releases", "spec_check", "Mark a design as finished and freeze that revision."},
};
constexpr Destination kNavPlan[] = {
    {PlmPage::Planning, "Planning", "plan_board", "Tasks, issues and milestones."},
    {PlmPage::Team, "Team", "team", "Share this project and exchange changes."},
};
constexpr Destination kNavMore[] = {
    {PlmPage::Compare, "Compare", "copy", "Put two versions side by side and see what changed."},
    {PlmPage::Git, "Source control", "git", "Work with a separate Git repository."},
    {PlmPage::Settings, "Project settings", "settings", "How this project saves and numbers its designs."},
};
constexpr NavGroup kNav[] = {
    {nullptr, kNavHome, IM_ARRAYSIZE(kNavHome)},
    {"Design", kNavDesign, IM_ARRAYSIZE(kNavDesign)},
    {"Plan", kNavPlan, IM_ARRAYSIZE(kNavPlan)},
    {"More", kNavMore, IM_ARRAYSIZE(kNavMore)},
};

const Destination& currentDestination() {
    const PlmPage page = g_plmHub.page == PlmPage::Issues ? PlmPage::Planning : g_plmHub.page;
    for (const auto& g : kNav)
        for (int i = 0; i < g.count; ++i)
            if (g.items[i].page == page) return g.items[i];
    return kNavHome[0];
}

bool destinationAvailable(PlmPage page) {
    if (page == PlmPage::Graph) return plmGraphAvailable();
    return true;
}

// The number a destination carries: work waiting there, never a total.
int destinationBadge(PlmPage page) {
    const PlmOverview& ov = g_plmHub.overview;
    if (page == PlmPage::Files) return ov.dirtyCount;
    if (page == PlmPage::Planning) return ov.openTasks + ov.openIssues;
    return 0;
}

// One sidebar entry. `slim` drops the label and leaves the icon with a tooltip.
bool navItem(const Destination& d, bool selected, bool slim) {
    const float h = metrics::px(34);
    const bool clicked = kit::rowBegin(d.label, h, selected);
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 ink = Palette::toU32(selected ? palette.accent : palette.text);
    const float cy = (mn.y + mx.y) * 0.5f, icon = metrics::px(18);
    const float ix = slim ? (mn.x + mx.x) * 0.5f : mn.x + metrics::px(18);
    plmDrawIcon(dl, d.icon, ImVec2(ix, cy), icon, ink);
    const int badge = destinationBadge(d.page);
    if (!slim) {
        float right = mx.x - metrics::px(10);
        if (badge > 0) {
            const std::string n = badge > 99 ? "99+" : std::to_string(badge);
            const float bh = metrics::px(18);
            const float bw = std::max(bh, ImGui::CalcTextSize(n.c_str()).x + metrics::px(10));
            float fill[4];
            Palette::withAlpha(palette.accent, fill, 0.18f);
            dl->AddRectFilled(ImVec2(right - bw, cy - bh * 0.5f), ImVec2(right, cy + bh * 0.5f),
                              Palette::toU32(fill), bh * 0.5f);
            kit::inkCenteredText(dl, ImGui::GetFont(), ImGui::GetFontSize() * 0.85f,
                                 ImVec2(right - bw * 0.5f, cy), Palette::toU32(palette.accent),
                                 n.c_str());
            right -= bw + metrics::px(6);
        }
        const float tx = mn.x + metrics::px(36);
        plmTextAt(dl, nullptr, ImVec2(tx, cy - ImGui::GetTextLineHeight() * 0.5f), ink, d.label,
                  right - tx);
    } else if (badge > 0) {
        dl->AddCircleFilled(ImVec2(ix + icon * 0.55f, cy - icon * 0.45f), metrics::px(3.5f),
                            Palette::toU32(palette.accent));
    }
    kit::rowEnd();
    if (hovered) {
        const std::string tip = slim ? std::string(d.label) + "\n" + d.help : std::string(d.help);
        ImGui::SetTooltip("%s", tip.c_str());
    }
    return clicked;
}

void navGroupLabel(AppState& st, const char* label, bool slim) {
    ImGui::Dummy(ImVec2(0, metrics::px(slim ? 6 : 10)));
    if (!label || slim) return;
    ImGui::Indent(metrics::px(10));
    ImGui::PushFont(st.fonts.medium);
    ImGui::PushStyleColor(ImGuiCol_Text, kit::toneVec(kit::Tone::Neutral));
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
    ImGui::PopFont();
    ImGui::Unindent(metrics::px(10));
}

void drawSidebar(AppState& st, bool slim) {
    auto& page = g_plmHub.page;
    const Destination& current = currentDestination();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ImGui::GetStyle().ItemSpacing.x, metrics::px(2)));
    for (const auto& g : kNav) {
        if (g.label) navGroupLabel(st, g.label, slim);
        for (int i = 0; i < g.count; ++i) {
            const Destination& d = g.items[i];
            if (destinationAvailable(d.page) && navItem(d, d.page == current.page, slim))
                page = d.page;
        }
    }
    static constexpr Destination kTour{PlmPage::Overview, "Guided tour", "ask",
                                       "A short walk through the everyday steps."};
    ImGui::Dummy(ImVec2(0, metrics::px(10)));
    if (navItem(kTour, false, slim)) plmStartGuidedTour();
    ImGui::PopStyleVar();
}

// Title and one line of help, the same on every page. Home carries the project's own name.
void drawPageHeader(AppState& st) {
    const Destination& d = currentDestination();
    const bool home = d.page == PlmPage::Overview;
    const std::string title = home ? plmProjectName(st) : std::string(d.label);
    ImGui::PushFont(st.fonts.h1);
    const std::string shown = kit::elide(title.c_str(), ImGui::GetContentRegionAvail().x);
    ImGui::TextUnformatted(shown.c_str());
    ImGui::PopFont();
    if (home) kit::itemTooltip(g_plmHub.projectDir.c_str());
    kit::dimText(d.help);
    // Working anywhere but on the main line changes what every page shows, so each one says so.
    if (const std::string& branch = g_plmHub.overview.branch; !branch.empty() && branch != "main") {
        ImGui::SameLine();
        kit::chip(("On branch " + branch).c_str(), kit::Tone::Warn, true,
                  "You are working on a branch. Switch or merge it in History, Graph.");
    }
    ImGui::Dummy(ImVec2(0, metrics::px(8)));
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
         "and restore — use the box on the Home page.",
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
    if (s_tourStep == 2) { go = "Go to Home"; goPage = PlmPage::Overview; }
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
void plmSelectHistoryGraph() { g_plmHub.page = PlmPage::History; g_plmHub.histView = 1; }
void plmSelectComparePage() { g_plmHub.page = PlmPage::Compare; }
void plmSelectSettingsPage() { g_plmHub.page = PlmPage::Settings; }
void plmSelectReleasesPage() { g_plmHub.page = PlmPage::Releases; }

void plmStartGuidedTour() {
    s_tourOn = true;
    s_tourStep = 0;
}

// Whatever page is showing, is it still waiting on data? Only the fetches that
// gate visible content count — this is the headless capture's "settled" signal.
bool plmBusy() {
    const PlmHubState& H = g_plmHub;
    if (H.itemsLoading || H.histLoading || H.versionsGraph.loading || H.outsideLoading ||
        graphThumbsBusy())
        return true;
    switch (H.page) {
        case PlmPage::Overview: return H.ovLoading;
        case PlmPage::Planning:
        case PlmPage::Issues:   return H.planLoading;
        case PlmPage::Files:
        case PlmPage::Releases: return H.itemsLoading;
        case PlmPage::History:  return H.histLoading || H.itemsLoading;
        case PlmPage::Git:      return H.gitLoading || H.gitDetailsLoading;
        case PlmPage::Team:     return H.teamLoading;
        case PlmPage::Settings: return H.setLoading;
        case PlmPage::Compare:  return plmCompareBusy();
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
        plmHistoryGraphOnProjectChanged();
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

    // If an optional RPC is gone, fall back to Home.
    if (g_plmHub.page == PlmPage::Graph && !plmGraphAvailable())
        g_plmHub.page = PlmPage::Overview;

    g_plmHub.titleFont = st.fonts.h2;
    g_plmHub.numberFont = st.fonts.h1;
    graphThumbsPump(st);     // pictures of designs, on whichever page shows them
    plmEnsureOverview(st);   // records changes made outside Chudware when binding a project

    // Sidebar on the left, page on the right. In a narrow pane the sidebar keeps only its
    // icons so the page never loses its width to navigation.
    const float M = metrics::px(12);
    const float paneW = ImGui::GetContentRegionAvail().x;
    const bool slim = paneW < metrics::px(860);
    const float navW = metrics::px(slim ? 46 : 184);
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    ImGui::Indent(M);
    // The shell sits on the workspace's own background; only cards and panels are raised.
    const auto bareChild = [](const char* id, const ImVec2& size, ImGuiWindowFlags flags = 0) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild(id, size, ImGuiChildFlags_None, flags);
        ImGui::PopStyleColor();
    };
    bareChild("##plm_nav", ImVec2(navW, -M));
    drawSidebar(st, slim);
    ImGui::EndChild();
    ImGui::SameLine(0.0f, metrics::px(slim ? 12 : 20));
    const ImVec2 split = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddLine(
        ImVec2(split.x - metrics::px(slim ? 6 : 10), split.y),
        ImVec2(split.x - metrics::px(slim ? 6 : 10),
               split.y + ImGui::GetContentRegionAvail().y - M),
        controlBorderU32(0.5f), metrics::stroke(1.0f));
    ImGui::PushID(proj.c_str());
    bareChild("##plm_main", ImVec2(-M, -M),
              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    drawPageHeader(st);
    if (g_plmHub.outsideLoading)
        kit::spinner("Recording outside changes");
    kit::inlineStatus(g_plmHub.outsideErr.c_str(), kit::Tone::Warn);
    ImGui::PushID(static_cast<int>(g_plmHub.page));
    bareChild("##plm_page", ImVec2(0, 0));
    switch (g_plmHub.page) {
        case PlmPage::Overview: plmDrawOverviewPage(st); break;
        case PlmPage::History:  plmDrawHistoryPage(st); break;
        case PlmPage::Files:    plmDrawFilesPage(st);    break;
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
    ImGui::EndChild();
    ImGui::PopID();
    ImGui::Unindent(M);
}

}  // namespace ui
