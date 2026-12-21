// Conversation and project overview. Keep the detailed run trace on demand.
#include "ai_workspace.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <unordered_map>

#include "imgui.h"
#include "imgui_internal.h"   // ImRect (glassPanel/adaptivePanel rects)

#include "core/app_state.h"
#include "ui/copilot/copilot.h"
#include "ui/copilot/copilot_internal.h"
#include "ui_theme.h"
#include "ui/metrics.h"            // cpMenu* rhythm tokens (gutter / row pad / gap / corner)
#include "ui/ai/agent_dag.h"
#include "ui/ai/current_run_view.h"
#include "ui/widgets/kit.h"        // ui::kit — the app-wide section header / empty state
#include "ui/ai/active_work.h"     // activeWorkPump (per-frame thumb queue)
#include "ui/ai/plan_board.h"
#include "ui/ai/ai_prefs.h"
#include "ui/settings_modal.h"     // drawHarnessSessionKnobs (shared Options-tab run-behavior grid)
#include "ui/ai/activity_view.h"   // composed Activity view (Active Work + Documents)
#include "ui/ai/insights_view.h"   // composed Insights view (Leaderboard + Metrics)

namespace ui {

// ---- local state ----------------------------------------------------------------
namespace {

struct AiWsState {
    int view = -1;  // -1 = not yet restored from ai_prefs (agent.ui_ai_view) on first draw.
    std::string traceSession;
    int compactPane = 0;  // Ephemeral: 0 = Chat, 1 = Workspace; never stored in ai_prefs.
    // Follow live runs: the last run id seen per session. A session is seeded silently on first
    // sight, so switching sessions (whose saved trace carries an old run id) never moves the
    // pane — only a NEW run in the same session does.
    std::unordered_map<std::string, std::string> seenRunByConv;
};

static AiWsState s_ai;

static void setView(int v) {
    s_ai.traceSession.clear();
    if (s_ai.view == v) return;
    s_ai.view = v;
    setAiWorkspaceView(v);
}


// coloredRowWash / glassRowBackground / glassPanel take a LOGICAL dp radius (they multiply by
// uiScale themselves), so hand them the shared cpMenu corner converted back to dp — one source
// of truth for the corner without double-scaling it.
inline float rowRoundDp() { return ui::metrics::cpMenuRowRound() / ui::uiScale; }

// ---- shared little helpers -> ui::kit --------------------------------------------
// Two of the app's duplicated painters lived here. They survive as file-local wrappers because
// this workspace's views spell them this way and they carry its two decisions: sections spaced by
// the caller, and an empty state that sits a third of the way down a full-height column.

// This workspace draws on the cpMenu* rhythm, and Density::Cozy IS that token family.
struct CozyDensity {
    CozyDensity()  { ui::kit::pushDensity(ui::kit::Density::Cozy); }
    ~CozyDensity() { ui::kit::popDensity(); }
    CozyDensity(const CozyDensity&)            = delete;
    CozyDensity& operator=(const CozyDensity&) = delete;
};

static void sectionHeader(const char* label) {
    const CozyDensity density;
    // `first`: the views space their own sections (an explicit cpMenuSectionGap between them), so
    // the shared painter must not add a second leading gap.
    ui::kit::sectionHeader(label, /*icon=*/nullptr, /*trailing=*/nullptr, /*count=*/-1,
                           /*first=*/true);
}

static void drawProjectChip(AppState& st) {
    const std::string projectDir = convProjectDir(st);
    const std::filesystem::path project(projectDir);
    std::string projectName = project.filename().string();
    if (projectName.empty() && !projectDir.empty())
        projectName = project.parent_path().filename().string();
    const std::string shortName = kit::elide(
        projectName.empty() ? "No project selected" : projectName.c_str(),
        ImGui::GetContentRegionAvail().x - kit::padX() * 2.0f);
    kit::chip(shortName.c_str(),
              projectName.empty() ? kit::Tone::Neutral : kit::Tone::Accent,
              false, projectDir.empty() ? nullptr : projectDir.c_str());
}

// Preserve the saved page ids and keep the four frequent destinations in sight.
static void drawWorkspaceTabs() {
    static const char* const views[] = {
        "Overview", "Plan", "Files", "Sessions", "Usage", "Settings", "Agents"
    };
    const float more = ImGui::CalcTextSize("More").x + metrics::U(8);
    const float width = ImGui::GetContentRegionAvail().x;
    int page = s_ai.view;
    if (width < metrics::px(416) || page >= 4) {
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::Combo("##workspace_view", &page, views, IM_ARRAYSIZE(views))) setView(page);
    } else {
        if (kit::segmented("##workspace_tabs", views, 4, &page,
                           width - more - ImGui::GetStyle().ItemSpacing.x)) setView(page);
        ImGui::SameLine();
        if (kit::secondaryButton("More", true, nullptr, ImVec2(more, 0)))
            ImGui::OpenPopup("##more_views");
        if (ImGui::BeginPopup("##more_views")) {
            for (int i : {6, 4, 5})
                if (ImGui::MenuItem(views[i], nullptr, s_ai.view == i)) setView(i);
            ImGui::EndPopup();
        }
    }
    kit::gapRow();
}

static void drawOverview(AppState& st, bool busy) {
    const std::string id = st.activeConvId();
    const auto summary = agentDagSummary(id);
    if (!summary.empty && !id.empty() && s_ai.traceSession == id) {
        if (kit::secondaryButton("Back to overview")) s_ai.traceSession.clear();
        drawCurrentRunView(st);
        return;
    }
    s_ai.traceSession.clear();
    if (kit::cardBegin("##work", "This session", "ai_panel")) {
        const ChatMsg* latest = st.chat.empty() ? nullptr : &st.chat.back();
        const bool failed = latest && !latest->fromUser && latest->errKind != ERR_NONE;
        if (busy) kit::spinner(st.livePhase.empty() ? "Working" : st.livePhase.c_str());
        else if (failed) kit::inlineStatus("Needs attention", kit::Tone::Warn);
        else if (!st.workerStarted) kit::inlineStatus("Connecting", kit::Tone::Neutral);
        else kit::chip(latest ? "Idle" : "Ready", kit::Tone::Ok);
        if (failed && !latest->errorHuman.empty()) ImGui::TextWrapped("%s", latest->errorHuman.c_str());
        if (st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size())
            kit::keyValueRow("Active document", st.docTabs[st.activeTab].title.c_str());
        const auto request = std::find_if(st.chat.rbegin(), st.chat.rend(),
                                         [](const ChatMsg& m) { return m.fromUser; });
        if (request != st.chat.rend()) {
            const auto text = kit::elide(request->text.substr(0, request->text.find('\n')).c_str(),
                                         ImGui::GetContentRegionAvail().x);
            ImGui::TextUnformatted(text.c_str());
            kit::itemTooltip(request->text.c_str());
        }
        if (!summary.empty) {
            std::vector<AgentTraceStep> steps;
            agentTraceRecentSteps(st, id, "main", 3, steps);
            for (const auto& step : steps) {
                if (step.kind == "Thinking" || step.title.empty()) continue;
                kit::keyValueRow(step.kind.c_str(), step.title.c_str());
            }
            if (kit::secondaryButton("View run details")) s_ai.traceSession = id;
        }
        const int live = subagentHubLiveCount();
        if (live > 0) {
            const std::string label = "Running agents (" + std::to_string(live) + ")";
            if (kit::secondaryButton(label.c_str())) setView(6);
        }
    }
    kit::cardEnd();

    const auto plan = std::find_if(st.chat.rbegin(), st.chat.rend(),
                                   [](const ChatMsg& m) { return m.planState.present; });
    if (plan != st.chat.rend() && !plan->planState.items.empty()) {
        const auto& tasks = plan->planState.items;
        int done = 0;
        const PlanItem* next = nullptr;
        for (const auto& item : tasks) {
            if (item.status == "done" || item.status == "pass") ++done;
            else if (!next || item.status == "running") next = &item;
        }
        const std::string progress = std::to_string(done) + " of " + std::to_string(tasks.size());
        kit::RowStyle row;
        row.icon = "plan_board";
        row.meta = progress.c_str();
        row.secondary = next ? next->title.c_str() : "Complete";
        if (kit::row("##plan", "Plan", row)) setView(1);
    }

    kit::gapSection();
    sectionHeader("Recent sessions");
    const auto project = convProjectKey(convProjectDir(st));
    std::vector<int> recent;
    for (int i = 0; i < (int)st.conversations.size(); ++i) {
        const auto& c = st.conversations[i];
        if (i != st.activeConv && !c.archived && !c.msgs.empty() && convProjectKey(c) == project)
            recent.push_back(i);
    }
    const size_t shown = std::min<size_t>(recent.size(), 5);
    std::partial_sort(recent.begin(), recent.begin() + shown, recent.end(), [&](int a, int b) {
        return st.conversations[a].msgs.back().ts > st.conversations[b].msgs.back().ts;
    });
    for (size_t i = 0; i < shown; ++i) {
        const auto& c = st.conversations[recent[i]];
        const auto age = st.convRunning(c.id) ? std::string("Running") : kit::fmtAgo(c.msgs.back().ts);
        kit::RowStyle row;
        row.meta = age.c_str();
        row.icon = "ai_panel";
        row.tooltip = c.title.c_str();
        if (kit::row(c.id.c_str(), c.title.c_str(), row)) {
            switchConversation(st, recent[i]);
            s_ai.compactPane = 0;
            return;
        }
    }
    if (!shown) kit::dimText("No other sessions in this project.");
    if (kit::secondaryButton("Browse sessions")) setView(3);
}

// ---- center: expanded chat --------------------------------------------------------

// Session header: which session this chat belongs to + the Sessions panel's New session action
// (newConversation — safe mid-run, runs are per session and keep streaming when parked), then
// the shared runtime banner the docked Copilot shows under its own header.
static void drawSessionHeader(AppState& st) {
    const Conversation* conv =
        (st.activeConv >= 0 && st.activeConv < (int)st.conversations.size())
            ? &st.conversations[(size_t)st.activeConv] : nullptr;
    const char* newLabel = "+ New session";
    const float x0     = ImGui::GetCursorPosX();
    const float availW = ImGui::GetContentRegionAvail().x;
    const float btnW   = ImGui::CalcTextSize(newLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    const std::string title = kit::elide(
        conv && !conv->title.empty() ? conv->title.c_str() : "New session",
        availW - btnW - ui::metrics::cpMenuLabelGap());
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(title.c_str());
    ImGui::SameLine(x0 + availW - btnW);
    if (kit::secondaryButton(newLabel)) {
        newConversation(st);
        st.prompt[0] = 0;
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Start a fresh session.");
    drawRuntimeBanner(st);
    ImGui::Dummy(ImVec2(0, ui::metrics::cpMenuRowGap()));
}

static void drawChatCenter(AppState& st, bool busy, bool canRun) {
    // Both layouts use the same session, transcript and draft state.
    drawSessionHeader(st);

    // Reserve the composer height measured last frame so the log fills the rest
    // (same one-frame-lag trick as the docked Copilot).
    static float s_composerH = 0.0f;
    const float composerGap = ui::metrics::cpMenuRowGap();
    const float reserve = (s_composerH > 0.0f ? s_composerH
                                            : ImGui::GetFrameHeightWithSpacing() * 4.0f) +
                          composerGap + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    const float logH = std::max(ui::metrics::stroke(1.0f),
        ImGui::GetContentRegionAvail().y - reserve - chatJumpToLatestFooterHeight());

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(ui::metrics::cpMenuGutter(), ui::metrics::px(8.0f)));
    ImGui::BeginChild("##ai_ws_chatlog", ImVec2(0, logH),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    // The chat column's slab is drawn by the host child; resolve the same surface id here so
    // the pill scrollbar picks up matching tones.
    const ImVec2 lw0 = ImGui::GetWindowPos();
    const AdaptiveSurface& logSurf = adaptivePanel(
        panelId("ai_ws_conv_glass"),
        ImRect(lw0, ImVec2(lw0.x + ImGui::GetWindowSize().x,
                           lw0.y + ImGui::GetWindowSize().y)),
        GlassGroup::Global);
    if (st.chat.empty()) {
        chatDrawEmptyState();
    } else {
        chatDrawLog(st);
        // Shared stick-to-bottom (releases on a user scroll-up). The region id scopes the flag
        // to this host so the docked Copilot column and the workspace never fight over one.
        chatLogStickToBottom("aiws.chatlog");
    }
    drawWindowPillScrollbarV(logSurf);
    ImGui::EndChild();
    ImGui::PopStyleColor();
    // A stable parent-layout gutter, outside the transcript and its pill-scrollbar lane.
    chatDrawJumpToLatest("aiws.chatlog");

    ImGui::Dummy(ImVec2(0, composerGap));
    ImGui::BeginGroup();
    chatDrawComposer(st, busy, canRun);   // the docked Copilot's real composer + send path
    ImGui::EndGroup();
    s_composerH = ImGui::GetItemRectSize().y;
}

// ---- Options view (v3): run-behavior + workspace-visibility knobs -------------------
// The model / API key / privacy controls are reachable ONLY on the main Settings page
// (Settings -> AI). This view keeps the run-behavior knobs (same config.json fields, no
// parallel store, shared verbatim with Settings -> AI -> Behavior via
// drawHarnessSessionKnobs and drawSubagentLimitKnobs) + the shared generation controls + the
// command-center visibility prefs (agent.ui_*). 2-col stretch-same tables keep every
// label/control pair aligned regardless of label length (a fixed SameLine(labelW) crowded
// longer labels against their control) and a left indent keeps content off the panel's glass
// edge.
static void drawOptionsView(AppState& st, bool busy) {
    const float S = ui::uiScale;
    const ImGuiTableFlags gridFlags =
        ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX;

    sectionHeader("Workspace");
    if (ImGui::BeginTable("##ai_ws_workspace", 2, gridFlags)) {
        ImGui::TableNextColumn();
        {
            int v = aiUiVerbosity();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(aiPrefCopy::kDetailLabel);
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::Combo("##ai_ws_verb", &v, aiPrefCopy::kDetailLevels, 3))
                setAiUiVerbosity(v);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", aiPrefCopy::kDetailHelp);
        }
        ImGui::TableNextColumn();
        {
            bool follow = aiFollowActiveSession();
            if (ImGui::Checkbox(aiPrefCopy::kFollowLabel, &follow))
                setAiFollowActiveSession(follow);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", aiPrefCopy::kFollowHelp);
        }
        ImGui::TableNextColumn();
        {
            bool prev = aiActiveWorkPreviews();
            if (ImGui::Checkbox(aiPrefCopy::kPreviewsLabel, &prev)) setAiActiveWorkPreviews(prev);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", aiPrefCopy::kPreviewsHelp);
        }
        ImGui::TableNextColumn();
        ImGui::Dummy(ImVec2(1, ImGui::GetFrameHeight()));
        ImGui::EndTable();
    }
    ImGui::Dummy(ImVec2(0, ui::metrics::cpMenuSectionGap()));

    // Shared with Settings -> AI -> Behavior and Agents: the exact same widgets/fields, one
    // source of truth. Covers plan/subagent/advisor preference, proactive advisor, vision,
    // offline mode, show-thoughts, redaction, chat display and, in Advanced mode, the subagent
    // tool-call budget and max nesting.
    sectionHeader("Workflow");
    if (ui::drawHarnessSessionKnobs(st, S)) saveSettings(st.settings);
    if (st.settings.showAdvanced) ui::drawSubagentLimitKnobs(S);
    ImGui::Dummy(ImVec2(0, ui::metrics::cpMenuSectionGap()));

    sectionHeader("Generation");
    if (ui::drawAiSettingsSection(st, busy, ui::AiSettingsSection::Generation))
        saveSettings(st.settings);
    ImGui::Dummy(ImVec2(0, ui::metrics::cpMenuSectionGap()));

    sectionHeader("More");
    if (ImGui::Button("Open full AI settings\xE2\x80\xA6")) {
        st.openSettings    = true;
        st.openSettingsTab = SettingsAI;
    }
    ImGui::Dummy(ImVec2(0, ui::metrics::cpMenuCtlGap()));
    ImGui::PushStyleColor(ImGuiCol_Text,
        ImVec4(palette.textDisabled[0], palette.textDisabled[1],
               palette.textDisabled[2], 1.0f));
    ImGui::TextWrapped("These settings are shared with the docked Copilot. Provider, model, "
                       "API key and privacy are in Settings > AI.");
    ImGui::PopStyleColor();
}

}  // anonymous namespace

// ---- public entry point ------------------------------------------------------------

// The nav-selected compartment beside the persistent main conversation.
static void drawViewPane(AppState& st, bool busy) {
    // (no local uiScale: every dimension below comes from ui::metrics)
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(ui::metrics::cpMenuGutter(), ui::metrics::px(8.0f)));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##ai_ws_view", ImVec2(0, 0),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();

    // Liquid-glass slab behind the whole pane (shared adaptive surface — the views fetch the
    // same panelId for their text tones, and the pill scrollbar its track/thumb tones).
    const ImVec2 vw0 = ImGui::GetWindowPos();
    const ImRect vRect(vw0, ImVec2(vw0.x + ImGui::GetWindowSize().x,
                                   vw0.y + ImGui::GetWindowSize().y));
    const AdaptiveSurface& viewSurf =
        adaptivePanel(panelId("ai_ws_view_glass"), vRect, GlassGroup::Global);
    glassPanel(ImGui::GetWindowDrawList(), vRect, GlassLevel::Thin, rowRoundDp(), viewSurf);

    // The child's WindowPadding gutter (cpMenuGutter) IS the left margin now — one indent for
    // every nav view, shared with the docked Copilot menus. The old ad-hoc Indent(6dp) stacked
    // on top of it and is gone.

    switch (s_ai.view) {
        case 0:
            drawOverview(st, busy);
            break;
        case 1:  // Plan: the active session's editable checklist + document checkpoints.
            drawPlanBoardView(st);
            break;
        case 2:  // Activity: live render grid of agent-edited docs + the documents panel.
            drawActivityView(st);
            break;
        case 3:  // Sessions: the docked Copilot's exact session list, in a wider pane.
            chatDrawSessionsList(st, busy);
            break;
        case 4:  // Insights: leaderboard board + token spend / usage aggregation.
            drawInsightsView(st);
            break;
        case 5:  // Options: run-behavior + workspace-visibility knobs.
            drawOptionsView(st, busy);
            break;
        case 6:  // Sub-agents: project-wide roster with docked details (current_run_view.cpp).
            drawSubagentHubView(st);
            break;
        default:
            setView(0);
            break;
    }
    drawWindowPillScrollbarV(viewSurf);
    ImGui::EndChild();
}

void drawAiWorkspace(AppState& st) {
    const float S      = ui::uiScale;
    const bool  busy   = st.convRunning(st.activeConvId());
    const bool  canRun = st.workerStarted && !busy;

    // Keep model discovery + the doc-bound conversation set fresh even when the docked
    // Copilot column is not drawn (this hub replaces it in the AI workspace).
    refreshModelAvailability(st, false);
    chatWorkspaceSync(st);
    activeWorkPump(st);  // drive at most one Active Work preview render per frame (thumb queue)
    // Poll on every compartment so project switches invalidate stale roster data promptly.
    pollCurrentRun(st);
    // Resume-safe autosave: the docked Copilot column (which normally drives this) is not
    // drawn while the AI tab is active, so flush streaming chat here too — a crash mid-turn
    // keeps the assistant text on disk (drafts ride the shared composer's savePromptDraft).
    maybePersistChatHistoryDebounced(st, /*force=*/false);
    if (s_ai.view < 0) s_ai.view = aiWorkspaceView();   // restore the last nav selection

    // Follow runs even while the compact layout is showing only Chat. Seeding a session is
    // silent, as before; only a new live run in that session changes the selected compartment.
    {
        const std::string convId = st.activeConvId();
        const std::string runId  = agentDagSummary(convId).runId;
        auto [seen, firstSight] = s_ai.seenRunByConv.try_emplace(convId, runId);
        if (!firstSight && seen->second != runId) {
            seen->second = runId;
            if (aiFollowActiveSession() && !runId.empty() && st.convRunning(convId))
                setView(0);
        }
    }

    // Keep the three-column arrangement only when chat, nav and a useful compartment all
    // fit. The breakpoint and bounds scale together; compact mode gives either pane the
    // full width without changing the persisted compartment selection. The Sub-agents hub
    // takes a larger share of the utility side (side-by-side roster and details) while the
    // chat keeps its minimum width.
    const float totalW  = ImGui::GetContentRegionAvail().x;
    const float gap     = 10.0f * S;
    const float chatMin = 360.0f * S;
    const float viewMin = 300.0f * S;
    const bool hubView  = s_ai.view == 6;
    const bool compact = totalW < chatMin + gap + viewMin;
    const bool overview = s_ai.view == 0 && s_ai.traceSession.empty();
    const float chatShare = overview ? 0.60f : (hubView ? 0.34f : 0.44f);
    const float chatCap   = overview ? totalW : (hubView ? 640.0f : 780.0f) * S;
    const float chatW = compact ? totalW :
        std::min(std::max(chatMin, std::min(totalW * chatShare, chatCap)),
                 totalW - gap - viewMin);

    if (compact) {
        const CozyDensity density;
        static const char* const panes[] = {"Chat", "Workspace"};
        kit::segmented("##ai_ws_compact_pane", panes, 2, &s_ai.compactPane);
        // Keep context alongside the switch when useful space remains; otherwise wrap it.
        const float remaining = totalW - ImGui::GetItemRectSize().x - gap;
        if (remaining >= ui::metrics::px(120.0f)) ImGui::SameLine(0.0f, gap);
        drawProjectChip(st);
        kit::gapRow();
    }

    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float  bodyH  = ImGui::GetContentRegionAvail().y;
    const ImU32  hairline = ui::Palette::toU32(palette.glassBorder);

    // ---- left: main chat ----------------------------------------------------------
    if (!compact || s_ai.compactPane == 0) {
        // Horizontal gutter is ASYMMETRIC: the pill scrollbar is clipped to this child, so the right
        // side must reserve a full kChatScrollbarLane or the chat runs under the bar. ImGui's
        // WindowPadding is symmetric, so push the WIDE (right) value and pull the LEFT edge back to
        // the shared cpMenuGutter with a negative Indent below.
        const float padL = ui::metrics::cpMenuGutter();
        const float padR = std::max(padL, ui::metrics::px(ui::kChatScrollbarLane));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padR, ui::metrics::px(8.0f)));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("##ai_ws_conv", ImVec2(chatW, 0),
                          ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
        if (padR > padL) ImGui::Indent(padL - padR);   // negative: pull the LEFT edge back to padL
        ImGui::PopStyleColor();
        ImGui::PopStyleVar();
        // Liquid-glass slab behind the conversation (same recipe as the view pane); the same
        // surface backs the pill scrollbar if the column ever overflows.
        const ImVec2 cw0 = ImGui::GetWindowPos();
        const ImRect cRect(cw0, ImVec2(cw0.x + ImGui::GetWindowSize().x,
                                     cw0.y + ImGui::GetWindowSize().y));
        const AdaptiveSurface& convSurf =
            adaptivePanel(panelId("ai_ws_conv_glass"), cRect, GlassGroup::Global);
        glassPanel(ImGui::GetWindowDrawList(), cRect, GlassLevel::Thin, rowRoundDp(), convSurf);
        drawChatCenter(st, busy, canRun);  // same state/send path as the dock
        if (padR > padL) ImGui::Unindent(padL - padR);  // undo before the scrollbar geometry read
        drawWindowPillScrollbarV(convSurf, ui::kChatScrollbar);  // same 9px right-edge bar as the dock
        ImGui::EndChild();
    }

    if (!compact) ImGui::SameLine(0.0f, gap);

    // ---- right: navigation + compartment -----------------------------------------
    if (!compact || s_ai.compactPane == 1) {
        // Pure layout wrapper: nav + view on wide surfaces, selector + view on compact ones.
        // The view carries its own gutter + pill scrollbar; the wrapper must never scroll
        // or grow a bar of its own — hence 0 padding and NoScrollbar|NoScrollWithMouse.
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::BeginChild("##ai_ws_right", ImVec2(0, 0), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();

        if (!compact) {
            drawProjectChip(st);
            kit::gapRow();
        }
        drawWorkspaceTabs();
        drawViewPane(st, busy);

        ImGui::EndChild();  // ##ai_ws_right
    }

    // Vertical hairline along the chat/utility boundary (full height).
    if (!compact) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float x = origin.x + chatW + gap * 0.5f;
        dl->AddLine(ImVec2(x, origin.y), ImVec2(x, origin.y + bodyH), hairline,
                    ui::metrics::stroke(1.0f));
    }

}

}  // namespace ui
