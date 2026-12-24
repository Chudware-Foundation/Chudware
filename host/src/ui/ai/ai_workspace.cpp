// See ai_workspace.h.
#include "ai_workspace.h"

#include <algorithm>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"   // ImRect (glassPanel/adaptivePanel rects)

#include "core/app_state.h"
#include "ui/ai/doc_preview.h"
#include "ui/ai/session_overview.h"
#include "ui/ai/subagents.h"
#include "ui/copilot/copilot.h"
#include "ui/copilot/copilot_internal.h"
#include "ui/copilot/image_lightbox.h"
#include "ui/metrics.h"            // cpMenu* rhythm tokens (gutter / row pad / gap / corner)
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {
namespace {

enum Pane { kSessions, kChat, kOverview };

struct AiWsState {
    int pane = kChat;             // what a narrow window shows
    std::string conv, sub;        // last frame's chat: opening another one brings the chat forward
};
AiWsState s_ai;

// This workspace draws on the cpMenu* rhythm, and Density::Cozy IS that token family.
struct CozyDensity {
    CozyDensity()  { kit::pushDensity(kit::Density::Cozy); }
    ~CozyDensity() { kit::popDensity(); }
    CozyDensity(const CozyDensity&)            = delete;
    CozyDensity& operator=(const CozyDensity&) = delete;
};

// One glass column with its own scrollbar. The pill scrollbar is clipped to the column, so the
// right side must keep a full kChatScrollbarLane or the content runs under the bar. ImGui's
// WindowPadding is symmetric: the wide (right) value is pushed and the left edge pulled back to
// the shared gutter. `margin` centres the content of a very wide column.
template <typename Body>
void column(const char* id, const char* glass, float width, float margin, Body&& body) {
    const float padL = metrics::cpMenuGutter() + margin;
    const float padR = std::max(padL, metrics::px(kChatScrollbarLane));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padR, metrics::px(8.0f)));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild(id, ImVec2(width, 0), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    const ImVec2 p0 = ImGui::GetWindowPos();
    const ImRect rect(p0, ImVec2(p0.x + ImGui::GetWindowSize().x, p0.y + ImGui::GetWindowSize().y));
    const AdaptiveSurface& surf = adaptivePanel(panelId(glass), rect, GlassGroup::Global);
    // glassPanel takes a LOGICAL dp radius (it multiplies by uiScale itself).
    glassPanel(ImGui::GetWindowDrawList(), rect, GlassLevel::Thin,
               metrics::cpMenuRowRound() / uiScale, surf);
    if (padR > padL) ImGui::Indent(padL - padR);
    body();
    if (padR > padL) ImGui::Unindent(padL - padR);
    drawWindowPillScrollbarV(surf, kChatScrollbar);   // the same bar as the docked Copilot
    ImGui::EndChild();
}

void drawSessions(AppState& st, bool busy) {
    // Safe mid-run: runs are per session and keep going when another one is shown.
    if (kit::primaryButton("+ New session", true, nullptr,
                           ImVec2(ImGui::GetContentRegionAvail().x, 0.0f))) {
        newConversation(st);
        st.prompt[0] = 0;
    }
    ImGui::Dummy(ImVec2(0, metrics::cpMenuCtlGap()));
    chatDrawSessionsList(st, busy);
}

void drawMainChat(AppState& st, bool busy, bool canRun) {
    const Conversation* conv = st.activeConv >= 0 && st.activeConv < (int)st.conversations.size()
        ? &st.conversations[(size_t)st.activeConv] : nullptr;
    ImGui::PushFont(st.fonts.medium);
    ImGui::TextUnformatted(kit::elide(conv && !conv->title.empty() ? conv->title.c_str()
                                                                   : "New session",
                                      ImGui::GetContentRegionAvail().x).c_str());
    ImGui::PopFont();
    drawRuntimeBanner(st);
    ImGui::Dummy(ImVec2(0, metrics::cpMenuRowGap()));

    // Reserve the composer height measured last frame so the log fills the rest
    // (same one-frame-lag trick as the docked Copilot).
    static float s_composerH = 0.0f;
    const float composerGap = metrics::cpMenuRowGap();
    const float reserve = (s_composerH > 0.0f ? s_composerH
                                              : ImGui::GetFrameHeightWithSpacing() * 4.0f) +
                          composerGap + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    const float logH = std::max(metrics::stroke(1.0f),
        ImGui::GetContentRegionAvail().y - reserve - chatJumpToLatestFooterHeight());

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(metrics::cpMenuGutter(), metrics::px(8.0f)));
    ImGui::BeginChild("##ai_ws_chatlog", ImVec2(0, logH),
                      ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleVar();
    // The chat column's slab is drawn by the host child; resolve the same surface id here so
    // the pill scrollbar picks up matching tones.
    const ImVec2 lw0 = ImGui::GetWindowPos();
    const AdaptiveSurface& logSurf = adaptivePanel(
        panelId("ai_ws_conv_glass"),
        ImRect(lw0, ImVec2(lw0.x + ImGui::GetWindowSize().x, lw0.y + ImGui::GetWindowSize().y)),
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

}  // namespace

void drawAiWorkspace(AppState& st) {
    const bool busy   = st.convRunning(st.activeConvId());
    const bool canRun = st.workerStarted && !busy;

    // Keep model discovery + the doc-bound conversation set fresh even when the docked
    // Copilot column is not drawn (this page replaces it in the AI workspace).
    refreshModelAvailability(st, false);
    chatWorkspaceSync(st);
    docPreviewPump(st);
    subagentsSync(st);
    // Resume-safe autosave: the docked Copilot column (which normally drives this) is not
    // drawn while the AI tab is active, so flush streaming chat here too — a crash mid-turn
    // keeps the assistant text on disk (drafts ride the shared composer's savePromptDraft).
    maybePersistChatHistoryDebounced(st, /*force=*/false);

    const CozyDensity density;
    const float total    = ImGui::GetContentRegionAvail().x;
    const float gap      = metrics::px(10.0f);
    const float chatMin  = metrics::px(420.0f);
    const float listW    = std::clamp(total * 0.17f, metrics::px(230.0f), metrics::px(300.0f));
    const float overW    = std::clamp(total * 0.25f, metrics::px(320.0f), metrics::px(440.0f));
    const bool  wide     = total >= listW + overW + chatMin + gap * 2.0f;
    const bool  twoFit   = !wide && total >= overW + chatMin + gap;

    const std::string conv = st.activeConvId();
    const std::string sub = viewedSubagent() ? viewedSubagent()->id : std::string();
    if (!wide && !twoFit && (conv != s_ai.conv || sub != s_ai.sub)) s_ai.pane = kChat;
    s_ai.conv = conv;
    s_ai.sub = sub;
    if (twoFit) {   // the chat stays; the other two take turns beside it
        static const char* const sides[] = {"Sessions", "Overview"};
        int side = s_ai.pane == kSessions ? 0 : 1;
        kit::segmented("##ai_ws_side", sides, 2, &side);
        s_ai.pane = side == 0 ? kSessions : kOverview;
        kit::gapRow();
    } else if (!wide) {
        static const char* const panes[] = {"Sessions", "Chat", "Overview"};
        kit::segmented("##ai_ws_pane", panes, 3, &s_ai.pane);
        kit::gapRow();
    }
    const bool showList = wide || s_ai.pane == kSessions;
    const bool showOver = wide || s_ai.pane == kOverview;
    const bool showChat = wide || twoFit || s_ai.pane == kChat;

    if (showList) {
        column("##ai_ws_sessions", "ai_ws_list_glass", showChat ? listW : 0.0f, 0.0f,
               [&] { drawSessions(st, busy); });
        if (showChat) ImGui::SameLine(0.0f, gap);
    }
    if (showChat) {
        const float w = ImGui::GetContentRegionAvail().x - (showOver ? overW + gap : 0.0f);
        // Lines longer than this are hard to read; a very wide window centres the chat instead.
        const float margin = std::max(0.0f, (w - metrics::px(1200.0f)) * 0.5f);
        column("##ai_ws_conv", "ai_ws_conv_glass", w, margin, [&] {
            if (viewedSubagent()) {
                drawSubagentChat(st);
                drawImageLightbox(st);   // normally rides on the composer, which is not drawn here
            } else {
                drawMainChat(st, busy, canRun);
            }
        });
        if (showOver) ImGui::SameLine(0.0f, gap);
    }
    if (showOver)
        column("##ai_ws_view", "ai_ws_view_glass", 0.0f, 0.0f, [&] { drawSessionOverview(st); });
}

}  // namespace ui
