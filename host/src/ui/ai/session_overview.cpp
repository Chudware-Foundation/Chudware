// See session_overview.h.
#include "ui/ai/session_overview.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"

#include "core/app_state.h"
#include "ui/ai/agent_dag.h"
#include "ui/ai/ai_prefs.h"
#include "ui/ai/doc_preview.h"
#include "ui/ai/plan_board.h"
#include "ui/ai/subagents.h"
#include "ui/anim.h"
#include "ui/copilot/agent_text.h"
#include "ui/copilot/copilot.h"
#include "ui/copilot/copilot_internal.h"
#include "ui/copilot/tool_phrase.h"
#include "ui/metrics.h"
#include "ui/ui_audit.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {
namespace {

ImU32 ink(const ImVec4& c) { return ImGui::ColorConvertFloat4ToU32(c); }

std::string firstLine(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    return a == s.npos ? std::string() : s.substr(a, s.find_first_of("\r\n", a) - a);
}

// ---- the open document --------------------------------------------------------------------------

struct DocKind { const char* icon; const char* name; };
DocKind docKind(const AppState::DocTab& t) {
    using K = AppState::DocTab::TabKind;
    switch (t.kind) {
        case K::Assembly:  return {"assembly", "Assembly"};
        case K::Drawing:   return {"ws_drawing", "Drawing"};
        case K::Schematic: return {"schematic", "Schematic"};
        case K::PCB:       return {"ecad_pcb", "PCB layout"};
        case K::Part:      break;
    }
    return {"part", "Part"};
}

void drawDocument(AppState& st) {
    const int active = st.activeTab;
    if (active < 0 || active >= (int)st.docTabs.size()) {
        kit::RowStyle row;
        row.icon = "part";
        row.secondary = "Whatever the AI opens or builds shows up here.";
        row.wrapSecondary = false;
        row.disabled = true;
        kit::row("##nothing_open", "No document open", row);
        return;
    }
    const AppState::DocTab& tab = st.docTabs[(size_t)active];
    const DocKind kind = docKind(tab);
    const float w = ImGui::GetContentRegionAvail().x;
    bool open = false;

    if (aiDocPreviews()) {
        const float h = std::floor(std::clamp(w * 0.56f, metrics::px(140.0f), metrics::px(300.0f)));
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        const ImVec2 p1(p0.x + w, p0.y + h);
        open = ImGui::InvisibleButton("##doc_preview", ImVec2(w, h));
        const bool hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        kit::itemTooltip("Open in its workspace");
        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (ImGui::IsItemVisible()) drawDocPreview(st, active, p0, p1);
        // The frame says whether the AI is changing this document right now.
        const float hv = anim::toward(ImGui::GetID("##doc_hover"), hovered ? 1.0f : 0.0f,
                                      anim::kFast);
        ImVec4 edge = ImLerp(kit::toneVec(kit::Tone::Neutral, 0.35f),
                             kit::toneVec(kit::Tone::Accent), hv);
        if (tab.aiPulse)
            edge = kit::toneVec(kit::Tone::Accent, 0.45f + 0.55f * anim::pulse());
        dl->AddRect(p0, p1, ink(edge), metrics::cpMenuChipRound(), 0,
                    metrics::stroke(tab.aiPulse ? 2.0f : 1.0f));
        kit::gapRow();
    }

    // Its name (a list of every open document when there are several) and the way to its workspace.
    const std::string name = tab.displayTitle().empty() ? kind.name : tab.displayTitle();
    const bool several = st.docTabs.size() > 1;
    const std::string line = tab.aiPulse ? std::string(kind.name) + " \xc2\xb7 being edited now"
                           : several     ? std::string(kind.name) + " \xc2\xb7 " +
                                               std::to_string(st.docTabs.size()) + " open"
                                         : std::string(kind.name);
    // A narrow column keeps its room for the document's name.
    const char* go = ImGui::GetContentRegionAvail().x < metrics::px(340.0f) ? "Open"
                                                                            : "Open in workspace";
    const float btnW = ImGui::CalcTextSize(go).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    kit::RowStyle row;
    row.icon = kind.icon;
    row.secondary = line.c_str();
    row.tooltip = several ? "Choose another open document to preview." : nullptr;
    row.actionsW = btnW + metrics::U(1.5f);
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemAllowOverlap();
    if (kit::row("##doc", name.c_str(), row) && several) ImGui::OpenPopup("##open_docs");
    const float rowH = ImGui::GetItemRectSize().y;
    const ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(p0.x + w - kit::padX() - btnW,
                                     p0.y + (rowH - ImGui::GetFrameHeight()) * 0.5f));
    open |= kit::secondaryButton(go);
    kit::itemTooltip("Go to its workspace to look closer or edit it.");
    ImGui::SetCursorScreenPos(after);
    if (ImGui::BeginPopup("##open_docs")) {
        for (int i = 0; i < (int)st.docTabs.size(); ++i) {
            ImGui::PushID(i);
            if (ImGui::MenuItem(st.docTabs[(size_t)i].displayTitle().c_str(),
                                docKind(st.docTabs[(size_t)i]).name, i == active) && i != active)
                st.switchToTab(i);   // stays on the AI page: the preview follows
            ImGui::PopID();
        }
        ImGui::EndPopup();
    }
    if (open) openDocInWorkspace(st, active);
}

// ---- what the session is doing ------------------------------------------------------------------

// The main agent's newest step in plain words; "" when it has none.
std::string currentStep(AppState& st, const std::string& conv) {
    static std::vector<AgentTraceStep> steps;
    agentTraceRecentSteps(st, conv, "main", 6, steps);
    for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
        if (it->kind == "Thinking") return "Thinking";
        if (it->kind == "Reply") return "Writing its reply";
        if (it->kind != "Tool call" || it->title.empty()) continue;
        const ToolPhrase phrase = toolPhrase(it->title, it->target, it->status != "failed");
        return phrase.detail.empty() ? phrase.title : phrase.title + ": " + phrase.detail;
    }
    return {};
}

void drawStatus(AppState& st, bool busy) {
    const ChatMsg* last = st.chat.empty() ? nullptr : &st.chat.back();
    const double lastTs = last ? std::max(last->ts, last->lastEventTs) : 0.0;
    kit::Status glyph = kit::Status::Pending;
    std::string state, detail, when;
    if (hasOpenAsk(st.chat)) {
        glyph = kit::Status::Retry;
        state = "Waiting for your answer";
        detail = "The question is in the main chat.";
    } else if (busy) {
        glyph = kit::Status::Running;
        state = currentStep(st, st.activeConvId());
        if (state.empty()) state = "Starting on your request";
        if (last && last->ts > 0.0) when = kit::fmtDuration(std::max(0.0, chatNowEpoch() - last->ts));
    } else if (last && !last->fromUser && last->errKind != ERR_NONE) {
        glyph = kit::Status::Failed;
        state = "Needs attention";
        detail = last->errorHuman;
    } else if (!st.workerStarted) {
        state = "Starting the AI service";
    } else if (!last) {
        state = "Ready";
        detail = "Tell the AI what to build to get started.";
    } else {
        glyph = kit::Status::Done;
        state = "Finished";
    }
    if (when.empty() && !busy && lastTs > 0.0) when = kit::fmtAgo(lastTs);

    kit::sectionHeader("Now", "activity", when.empty() ? nullptr : when.c_str());
    kit::statusGlyphInline(glyph);
    ImGui::SameLine(0.0f, metrics::U(1.5f));
    state = foldToAtlasGlyphs(state);
    ImGui::TextUnformatted(kit::elide(state.c_str(), ImGui::GetContentRegionAvail().x).c_str());
    kit::itemTooltip(state.c_str());
    ImGui::Indent(ImGui::GetTextLineHeight() + metrics::U(1.5f));   // under the state's text
    if (!detail.empty()) {
        const std::string text = foldToAtlasGlyphs(detail);
        if (glyph == kit::Status::Failed) ImGui::TextWrapped("%s", text.c_str());
        else {
            kit::dimText(kit::elide(text.c_str(), ImGui::GetContentRegionAvail().x).c_str());
            kit::itemTooltip(text.c_str());
        }
    }
    const auto request = std::find_if(st.chat.rbegin(), st.chat.rend(), [](const ChatMsg& m) {
        return m.fromUser && !firstLine(m.text).empty();
    });
    if (request != st.chat.rend()) {
        const std::string text = foldToAtlasGlyphs("You asked: " + firstLine(request->text));
        kit::dimText(kit::elide(text.c_str(), ImGui::GetContentRegionAvail().x).c_str());
        kit::itemTooltip(request->text.c_str());
    }
    ImGui::Unindent(ImGui::GetTextLineHeight() + metrics::U(1.5f));
}

// ---- sub-agents ---------------------------------------------------------------------------------

struct Place {
    const char* id;
    std::string name, line, right, tip;
    kit::Status glyph = kit::Status::Pending;
    int depth = 0;
    bool here = false, bad = false;
    kit::Tone tone = kit::Tone::Info;   // of the place: a sub-agent's chat is blue everywhere
};

// One chat of the session. The one on screen is outlined in the colour of its place, which a
// sub-agent's banner and message box carry too.
bool drawPlace(AppState& st, const Place& p) {
    const AdaptiveSurface& surf = chatSurf();
    const float lineH = ImGui::GetTextLineHeight();
    const float gap = metrics::U(0.5f);
    const float w = ImGui::GetContentRegionAvail().x;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float h = lineH * 2.0f + gap + kit::padY() * 2.0f;
    const bool clicked = kit::rowBegin(p.id, h, false);
    const bool hovered = ImGui::IsItemHovered();
    audit::nameItem(ImGui::GetItemID(), p.name.c_str());
    if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (p.here) {
        const ImVec2 p1(p0.x + w, p0.y + h);
        const float round = metrics::cpMenuChipRound();
        dl->AddRectFilled(p0, p1, ink(kit::toneVec(p.tone, 0.10f)), round);
        dl->AddRect(p0, p1, ink(kit::toneVec(p.tone, 0.75f)), round, 0, metrics::stroke(1.0f));
    }
    const float top = p0.y + kit::padY();
    float x = p0.x + kit::padX() + metrics::U(3.0f) * (float)std::min(p.depth, 4);
    kit::statusGlyph(dl, ImVec2(x + lineH * 0.5f, top + lineH * 0.5f), lineH * 0.30f, p.glyph, surf);
    x += lineH + metrics::U(1.5f);
    float right = p0.x + w - kit::padX();
    if (!p.right.empty()) {
        const float rw = ImGui::CalcTextSize(p.right.c_str()).x;
        dl->AddText(ImVec2(right - rw, top), ink(surf.textTertiary), p.right.c_str());
        right -= rw + metrics::U(2.0f);
    }
    ImGui::PushFont(st.fonts.medium);
    dl->AddText(ImVec2(x, top), ink(surf.textPrimary),
                kit::elide(p.name.c_str(), std::max(right - x, lineH)).c_str());
    ImGui::PopFont();
    dl->AddText(ImVec2(x, top + lineH + gap),
                ink(p.here ? kit::toneOn(p.tone, surf)
                    : p.bad ? kit::toneOn(kit::Tone::Err, surf) : surf.textSecondary),
                kit::elide(p.line.c_str(), std::max(p0.x + w - kit::padX() - x, lineH)).c_str());
    kit::rowEnd();
    if (hovered) kit::tooltip(p.tip.c_str());
    return clicked;
}

kit::Status placeGlyph(const std::string& word) {
    return word == "Finished" ? kit::Status::Done
         : word == "Failed"   ? kit::Status::Failed
         : word == "Stopped"  ? kit::Status::Skipped
         : word == "Paused"   ? kit::Status::Pending
                              : kit::Status::Running;
}

void drawSubagents(AppState& st, bool busy) {
    const std::vector<SubagentInfo>& all = sessionSubagents();
    if (all.empty()) return;
    constexpr int kRows = 7;   // folded
    static bool s_all = false;
    const SubagentInfo* viewed = viewedSubagent();
    const int total = (int)all.size();
    int live = 0;
    for (const SubagentInfo& a : all) live += a.live ? 1 : 0;
    const std::string trailing = live ? std::to_string(live) + " working" : std::string();
    kit::sectionHeader("Sub-agents", "team", live ? trailing.c_str() : nullptr, total);

    std::string go;
    bool leave = false;
    Place home;
    home.id = "##main_chat";
    home.name = "Main chat";
    home.here = !viewed;
    home.tone = kit::Tone::Accent;
    home.glyph = busy ? kit::Status::Running : kit::Status::Done;
    home.line = hasOpenAsk(st.chat) ? "Waiting for your answer"
              : home.here           ? "You are here"
                                    : "This session's own conversation";
    home.tip = home.here ? "The chat you are reading." : "Go back to this session's main chat.";
    leave = drawPlace(st, home);

    // Folded: the chat being read and the working ones first, then the rest from the top.
    std::vector<char> keep((size_t)total, s_all || total <= kRows);
    if (!keep[0]) {
        int shown = 0;
        auto take = [&](auto&& want) {
            for (int i = 0; i < total && shown < kRows; ++i)
                if (!keep[(size_t)i] && want(all[(size_t)i])) { keep[(size_t)i] = 1; ++shown; }
        };
        take([&](const SubagentInfo& a) { return viewed && a.id == viewed->id; });
        take([](const SubagentInfo& a) { return a.live; });
        take([](const SubagentInfo&) { return true; });
    }
    for (int i = 0; i < total; ++i) {
        if (!keep[(size_t)i]) continue;
        const SubagentInfo& a = all[(size_t)i];
        const std::string word = subagentStatusWord(a);
        const std::string task = firstLine(a.task);
        Place p;
        p.id = a.id.c_str();
        p.name = a.name;
        p.here = viewed && viewed->id == a.id;
        p.depth = a.depth;
        p.glyph = placeGlyph(word);
        p.bad = word == "Failed";
        p.line = p.here ? "You are here"
               : p.bad && !a.note.empty() ? firstLine(a.note)
               : a.live && !a.lastStep.empty() ? a.lastStep
               : !task.empty() ? task
               : a.earlier ? "From an earlier message"
                           : word;
        const double secs = subagentElapsed(a);
        p.right = secs >= 0.0 ? kit::fmtDuration(secs) : a.endTs > 0.0 ? kit::fmtAgo(a.endTs) : "";
        p.tip = a.name + "\n" + word;
        if (a.tools > 0)
            p.tip += " \xc2\xb7 " + std::to_string(a.tools) + (a.tools == 1 ? " tool call"
                                                                            : " tool calls");
        if (const std::string runs = copilot::subRunUsageLine(a.usage, shortModelName(a.model));
            !runs.empty())
            p.tip += "\n" + runs;
        if (!a.task.empty()) p.tip += "\n\n" + a.task;
        p.tip += p.here ? "\n\nThe chat you are reading." : "\n\nClick to read its chat or message it.";
        if (drawPlace(st, p)) { leave = true; go = a.id; }
    }
    if (total > kRows) {
        const std::string label = s_all ? "Show fewer" : "Show all " + std::to_string(total);
        if (kit::secondaryButton(label.c_str())) s_all = !s_all;
    }
    if (leave) viewSubagent(st, go);   // last: it changes what the rows above point at
}

// ---- usage --------------------------------------------------------------------------------------

void drawUsage(AppState& st) {
    if (st.chat.empty()) return;
    const ContextFill fill = viewedContextFill(st);
    if (fill.known) {
        kit::sectionHeader("Usage", "performance");
        const std::string caption = "Context: " + fill.text;
        kit::progressBar(fill.fraction, caption.c_str(),
                         fill.fraction >= kUsageCritFrac   ? kit::Tone::Err
                         : fill.fraction >= kUsageWarnFrac ? kit::Tone::Warn
                                                           : kit::Tone::Ok);
        if (!fill.note.empty()) kit::itemTooltip(fill.note.c_str());
        kit::gapRow();
    } else {
        kit::gapSection();
    }
    drawSessionCostStrip(st);
}

}  // namespace

void drawSessionOverview(AppState& st) {
    const bool busy = st.convRunning(st.activeConvId());
    const std::filesystem::path project = std::filesystem::u8path(convProjectDir(st));
    const std::string name = (project.has_filename() ? project : project.parent_path())
                                 .filename().u8string();
    cpMenuHeader(st.fonts, "Session overview", name.empty() ? nullptr : name.c_str());
    // A lot to list beside the chat: smaller row padding than the chat column, and no double gaps.
    kit::pushDensity(kit::Density::Compact);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ImGui::GetStyle().ItemSpacing.x, metrics::px(3.0f)));
    drawDocument(st);
    drawStatus(st, busy);
    drawSubagents(st, busy);
    drawPlanSection(st);
    chatDrawSessionFiles(st);
    drawUsage(st);
    drawCheckpointsSection(st);
    kit::gapSection();
    ImGui::PopStyleVar();
    kit::popDensity();
}

}  // namespace ui
