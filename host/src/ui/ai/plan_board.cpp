// See plan_board.h. The active conversation owns the editable PlanState checklist;
// checkpoints belong to the selected project document and are never a global timeline.
// The plan JSON snapshot matches conversations.cpp's planStateToJson shape.
#include "ui/ai/plan_board.h"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // ImRect

#include "core/app_state.h"
#include "ui/copilot/copilot_internal.h"  // chat history, project scope, AI checkpoints
#include "ui/ai/doc_preview.h"             // saved/unsaved document project ownership
#include "ui_theme.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"   // ui::kit — the shared section header / empty state / tone table

namespace ui {
namespace {

// ---- plan snapshot (de)serialization --------------------------------------------
// Byte-compatible with planStateToJson in ui/copilot/conversations.cpp.

nlohmann::json pbPlanToJson(const PlanState& ps) {
    nlohmann::json j = nlohmann::json::object();
    j["shape"] = ps.shape;
    j["title"] = ps.title;
    j["summary"] = ps.summary;
    j["revision"] = ps.revision;
    j["from_event"] = ps.fromEvent;
    nlohmann::json items = nlohmann::json::array();
    for (const auto& it : ps.items) {
        items.push_back({{"id", it.id},
                         {"title", it.title},
                         {"desc", it.desc},
                         {"status", it.status},
                         {"kind", it.kind},
                         {"phase", it.phase},
                         {"parent_id", it.parent_id}});
    }
    j["items"] = std::move(items);
    if (!ps.edges.empty()) {
        nlohmann::json edges = nlohmann::json::array();
        for (const auto& e : ps.edges)
            edges.push_back({{"from", e.from}, {"to", e.to}});
        j["edges"] = std::move(edges);
    }
    return j;
}

// The conversation's message buffer: the ACTIVE conversation's messages live in
// AppState::chat; inactive ones park in Conversation::msgs.
const std::vector<ChatMsg>* pbMsgsForConv(const AppState& st, const std::string& convId) {
    if (st.activeConv >= 0 && st.activeConv < (int)st.conversations.size() &&
        st.conversations[st.activeConv].id == convId)
        return &st.chat;
    for (const auto& c : st.conversations)
        if (c.id == convId) return &c.msgs;
    return nullptr;
}

std::vector<ChatMsg>* pbMsgsForConv(AppState& st, const std::string& convId) {
    if (st.activeConv >= 0 && st.activeConv < (int)st.conversations.size() &&
        st.conversations[st.activeConv].id == convId)
        return &st.chat;
    for (auto& c : st.conversations)
        if (c.id == convId) return &c.msgs;
    return nullptr;
}

// The "current" plan = the newest message carrying one (later turns supersede).
ChatMsg* pbActivePlanMsg(AppState& st) {
    for (auto it = st.chat.rbegin(); it != st.chat.rend(); ++it)
        if (it->planState.present) return &*it;
    return nullptr;
}

// ---- edit bookkeeping -------------------------------------------------------------

// Short note under the plan header after an edit that went somewhere (steered / pending).
double      s_noteUntil = 0.0;
std::string s_noteText;
// Sessions whose plan was edited while no run could take the change; the next user turn in that
// session carries the edited plan (planBoardTakeEditsForTurn). Never a queued prompt: a plan
// edit must not start a turn on its own.
std::unordered_set<std::string> s_pendingPlanEdits;
// Inline-rename state (one row at a time; owner = the ChatMsg holding the plan, so a
// conversation switch or a new plan drops any in-flight edit).
int         s_renameIdx   = -1;
const void* s_renameOwner = nullptr;
bool        s_renameFocus = false;
char        s_renameBuf[256] = {0};
int         s_itemCtr = 0;

// Status words the agent reads (same set the overview shows).
const char* pbStatusLabel(const std::string& s);

// The whole checklist as plain text, so the agent sees the plan as the user left it rather than
// a lone delta it has to replay.
std::string pbPlanAsText(const PlanState& ps) {
    std::string out = "Current plan";
    if (!ps.title.empty()) out += " (" + ps.title + ")";
    out += ":";
    if (ps.items.empty()) return out + " (no items)";
    int n = 0;
    for (const auto& it : ps.items) {
        out += "\n" + std::to_string(++n) + ". [" + pbStatusLabel(it.status) + "] " +
               (it.title.empty() ? it.id : it.title);
    }
    return out;
}

// Persist, then tell the agent. While this session's run is live the change is steered into
// that run (the composer's control channel — reaches a turn that holds the agent lane). With no
// live run, or before the run has announced its id, the edit stays local and rides with the
// next message the user sends in this session.
void pbAfterEdit(AppState& st, const std::string& summary) {
    markChatHistoryDirty();
    for (auto& m : st.chat) m.uiCachedH = -1.0f;  // the plan card's height may change
    ChatMsg* msg = pbActivePlanMsg(st);
    if (msg) {
        ++msg->revision;
        chatLogMessageChanged(*msg);
    }
    const std::string convId = st.activeConvId();
    std::string runId;
    if (st.workerStarted && aiTurnActive(st)) {
        if (JobState* run = st.runIfExists(convId)) {
            std::lock_guard<std::mutex> lk(run->mtx);
            runId = run->runId;
        }
    }
    if (!runId.empty() && msg) {
        agentControlDispatch(st, runId,
                             "The user edited the plan: " + summary + ".\n" +
                                 pbPlanAsText(msg->planState));
        s_pendingPlanEdits.erase(convId);   // the steer carried the full plan
        s_noteText  = "Plan change sent to the current run.";
        s_noteUntil = ImGui::GetTime() + 6.0;
        return;
    }
    s_pendingPlanEdits.insert(convId);
    if (aiTurnActive(st)) {
        s_noteText  = "Plan change will go with your next message.";
        s_noteUntil = ImGui::GetTime() + 6.0;
    }
}

void pbDropRename() { s_renameIdx = -1; s_renameFocus = false; }

// ---- status mapping ---------------------------------------------------------------
// PlanItem.status contract: pending|running|pass|fail|done|abandoned. The overview shows
// Pending/Active/Done/Dropped plus Failed — a failed check needs attention, it is not a decision
// to drop the item, so it never shares Dropped's label or weight.

bool pbIsFailed(const std::string& s) { return s == "fail" || s == "failed"; }

const char* pbStatusLabel(const std::string& s) {
    if (s == "running" || s == "active") return "Active";
    if (s == "done" || s == "pass") return "Done";
    if (pbIsFailed(s)) return "Failed";
    if (s == "stopped" || s == "interrupted" || s == "cancelled") return "Stopped";
    if (s == "abandoned" || s == "dropped") return "Dropped";
    return "Pending";
}

// Click cycle Pending -> Active -> Done -> Dropped -> Pending. Failed sits outside it: clicking a
// Failed chip is an explicit retry back to Pending, and nothing cycles INTO Failed.
std::string pbStatusNext(const std::string& s) {
    if (s == "running" || s == "active") return "done";
    if (s == "done" || s == "pass") return "abandoned";
    if (pbIsFailed(s) || s == "abandoned" || s == "dropped" ||
        s == "stopped" || s == "interrupted" || s == "cancelled") return "pending";
    return "running";
}

kit::Status pbGlyph(const std::string& s) {
    const std::string label = pbStatusLabel(s);
    return label == "Active"  ? kit::Status::Running
         : label == "Done"    ? kit::Status::Done
         : label == "Failed"  ? kit::Status::Failed
         : label == "Pending" ? kit::Status::Pending
                              : kit::Status::Skipped;   // Stopped, Dropped
}

// ---- small helpers -----------------------------------------------------------------

constexpr int kPlanRows       = 8;    // longer lists fold to this many, around where work is
constexpr int kCheckpointRows = 6;

// "Show all 23" / "Show fewer" under a folded list.
void pbShowAll(bool& all, int total, int fold) {
    if (total <= fold) return;
    const std::string label = all ? "Show fewer" : "Show all " + std::to_string(total);
    if (kit::secondaryButton(label.c_str())) all = !all;
}

// "2026-07-23T14:02:11Z" -> "14:02:11" (keep the raw string when it isn't ISO-ish).
std::string pbShortTime(const std::string& iso) {
    const size_t t = iso.find('T');
    if (t == std::string::npos || t + 1 >= iso.size())
        return iso.size() > 12 ? iso.substr(0, 12) : iso;
    return iso.substr(t + 1, 8);
}

// ---- ai_vc timeline ----------------------------------------------------------------

struct PbCheckpoint {
    std::string id;
    int         turn = -1;
    std::string label;
    std::string when;
    std::string kind;      // "prompt" | "tool" | ""
};

struct PbTimeline {
    bool        loading = false;
    double      lastFetch = 0.0;
    std::string lastDoc;
    std::vector<PbCheckpoint> cps;
    std::string confirmId;          // inline click-again confirm, never a modal
    double      confirmUntil = 0.0;
};
PbTimeline s_tl;

const AppState::DocTab* pbActiveProjectDoc(const AppState& st,
                                           const std::string& projectDir) {
    if (st.activeTab < 0 || st.activeTab >= (int)st.docTabs.size()) return nullptr;
    const auto& tab = st.docTabs[(size_t)st.activeTab];
    return agentDocInProject(tab.path, tab.projectDir, projectDir) ? &tab : nullptr;
}

std::string pbActiveDocId(AppState& st) {
    const auto* tab = pbActiveProjectDoc(st, convProjectDir(st));
    return tab ? tab->docId : std::string();
}

// Same "method not registered" envelopes the chat-side AI-VC code accepts (kept in
// sync with aiVcIsAbsent in ui/copilot/cards.cpp — that helper is file-static there).
bool pbTlAbsent(const core::RpcResult& r) {
    if (!r.ok) {
        const std::string& e = r.err;
        return e.find("unknown") != std::string::npos ||
               e.find("not found") != std::string::npos ||
               e.find("not_found") != std::string::npos ||
               e.find("method") != std::string::npos;
    }
    if (!r.result.is_object()) return false;
    if (r.result.contains("code")) {
        const std::string c = r.result.value("code", std::string());
        if (c == "unknown_method" || c == "method_not_found" || c == "not_implemented" ||
            c == "unknown" || c.find("unknown") != std::string::npos)
            return true;
    }
    if (!r.result.value("ok", true)) {
        const std::string reason = r.result.value("reason", std::string());
        if (reason == "unknown_method" || reason == "method_not_found" ||
            reason == "not_implemented" || reason == "no_vault")
            return true;
    }
    return false;
}

// One request in flight, every few seconds: the overview is always on screen.
void pbPollTimeline(AppState& st) {
    const std::string doc = pbActiveDocId(st);
    if (doc != s_tl.lastDoc) s_tl.cps.clear();   // never list another document's checkpoints
    if (!st.workerStarted || !s_aiVc.available || s_tl.loading) return;
    if (doc.empty()) { s_tl.lastDoc.clear(); return; }  // never fetch the worker's global timeline
    const double now = ImGui::GetTime();
    if (doc == s_tl.lastDoc && now - s_tl.lastFetch < 5.0) return;
    if (now - s_tl.lastFetch < 0.4) return;
    s_tl.loading   = true;
    s_tl.lastFetch = now;
    s_tl.lastDoc   = doc;
    st.rpc.call("plm_timeline", {{"doc_id", doc}}, [doc](const core::RpcResult& r) {
        s_tl.loading = false;
        if (s_tl.lastDoc != doc) return;   // doc switched mid-flight — next frame refetches
        if (pbTlAbsent(r)) s_aiVc.available = false;   // shared with the chat-side AI-VC chrome
        // Busy or failed: keep what is listed and ask again at the next period.
        if (!r.ok || !r.result.is_object() || !r.result.value("ok", true)) return;
        s_tl.cps.clear();
        auto it = r.result.find("checkpoints");
        if (it == r.result.end() || !it->is_array()) return;
        for (const auto& c : *it) {
            if (!c.is_object()) continue;
            PbCheckpoint cp;
            // Null-safe reads: plm_timeline emits null for session_id / msg_idx / parent, and
            // nlohmann's value() throws type_error.302 on an existing-but-null key, which kills
            // the whole parse inside the rpc callback (see cards.cpp's aiVc parse).
            auto js = [](const nlohmann::json& o, const char* k) -> std::string {
                auto it = o.find(k);
                if (it == o.end() || !it->is_string()) return std::string();
                return it->get<std::string>();
            };
            cp.id = js(c, "id");
            if (c.contains("turn") && c["turn"].is_number())
                cp.turn = c["turn"].is_number_integer() ? c["turn"].get<int>()
                                                        : (int)c["turn"].get<double>();
            cp.when = js(c, "when");
            if (cp.when.empty()) cp.when = js(c, "time");
            cp.label = js(c, "label");
            cp.kind = js(c, "kind");
            s_tl.cps.push_back(std::move(cp));
        }
    });
}

// One plan step: a status glyph that cycles on click, and a title that renames on click.
// Returns the edit it asks for; the caller applies it once the list is no longer being walked.
enum class PbEdit { None, Up, Down, Remove };
PbEdit pbDrawItem(AppState& st, PlanState& plan, int i) {
    PlanItem& it = plan.items[(size_t)i];
    PbEdit edit = PbEdit::None;
    const AdaptiveSurface& surf = chatSurf();
    const float lineH = ImGui::GetTextLineHeight();
    const std::string name = it.title.empty() ? it.id : it.title;
    const std::string status = pbStatusLabel(it.status);

    ImGui::SetNextItemAllowOverlap();
    const float w = ImGui::GetContentRegionAvail().x;
    const bool clicked = kit::rowBegin("##step", 0.0f, status == "Active");
    const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenOverlappedByItem);
    const bool tip = ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort);
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) ImGui::OpenPopup("##step_menu");
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float right = p.x - kit::padX() + w - kit::padX();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    if (ImGui::InvisibleButton("##status", ImVec2(lineH, lineH))) {
        it.status = pbStatusNext(it.status);
        pbAfterEdit(st, status == "Failed" ? "marked '" + name + "' to retry (Pending)"
                                           : "'" + name + "' -> " + pbStatusLabel(it.status));
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        kit::tooltip((status + ". Click to change.").c_str());
    }
    kit::statusGlyph(dl, ImVec2(p.x + lineH * 0.5f, p.y + lineH * 0.5f), lineH * 0.30f,
                     pbGlyph(it.status), surf);

    const float x = p.x + lineH + metrics::U(1.5f);
    const float btn = lineH + metrics::U(1.0f);
    const float textW = right - x - (hovered ? btn + metrics::U(1.0f) : 0.0f);
    if (s_renameIdx == i) {
        ImGui::SetCursorScreenPos(ImVec2(x, p.y));
        ImGui::SetNextItemWidth(right - x);
        if (s_renameFocus) {
            ImGui::SetKeyboardFocusHere();
            s_renameFocus = false;
        }
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(metrics::U(0.5f), 0.0f));
        bool commit = ImGui::InputText("##rename", s_renameBuf, sizeof(s_renameBuf),
                                       ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::PopStyleVar();
        if (ImGui::IsItemDeactivated()) commit = true;
        if (commit) {
            std::string neo(s_renameBuf);
            const size_t a = neo.find_first_not_of(" \t");
            const size_t b = neo.find_last_not_of(" \t");
            neo = a == std::string::npos ? std::string() : neo.substr(a, b - a + 1);
            if (!neo.empty() && neo != it.title) {
                it.title = neo;
                pbAfterEdit(st, "renamed item to '" + neo + "'");
            }
            pbDropRename();
        }
    } else {
        // A failed step needs attention, so it keeps full ink; only finished and dropped ones dim.
        const ImVec4 ink = status == "Dropped" || status == "Stopped" ? surf.textTertiary
                         : status == "Done"                           ? surf.textSecondary
                                                                      : surf.textPrimary;
        const std::string shown = kit::elide(name.c_str(), std::max(textW, lineH));
        dl->AddText(ImVec2(x, p.y), ImGui::ColorConvertFloat4ToU32(ink), shown.c_str());
        if (clicked) {
            s_renameIdx = i;
            s_renameFocus = true;
            std::snprintf(s_renameBuf, sizeof(s_renameBuf), "%s", name.c_str());
        }
        if (tip) {
            std::string text = name;
            if (!it.desc.empty()) text += "\n" + it.desc;
            kit::tooltip((text + "\n\nClick to rename. Right-click to move or remove.").c_str());
        }
        if (hovered) {
            ImGui::SetCursorScreenPos(ImVec2(right - btn, p.y - metrics::U(0.5f)));
            if (kit::iconButton("remove", "cancel_x", "Remove this step", true, kit::Tone::Neutral,
                                btn))
                edit = PbEdit::Remove;
        }
    }
    if (ImGui::BeginPopup("##step_menu")) {
        if (ImGui::MenuItem("Move up", nullptr, false, i > 0)) edit = PbEdit::Up;
        if (ImGui::MenuItem("Move down", nullptr, false, i + 1 < (int)plan.items.size()))
            edit = PbEdit::Down;
        if (ImGui::MenuItem("Remove")) edit = PbEdit::Remove;
        ImGui::EndPopup();
    }
    kit::rowEnd();
    return edit;
}

}  // namespace

void drawPlanSection(AppState& st) {
    ChatMsg* msg = pbActivePlanMsg(st);
    if (s_renameOwner != (const void*)msg) {
        s_renameOwner = (const void*)msg;
        pbDropRename();
    }
    if (!msg) return;
    PlanState& plan = msg->planState;
    const int total = (int)plan.items.size();
    int done = 0, failed = 0, open = -1;
    for (int i = 0; i < total; ++i) {
        const std::string label = pbStatusLabel(plan.items[(size_t)i].status);
        if (label == "Done") ++done;
        if (label == "Failed") ++failed;
        if (open < 0 && (label == "Active" || label == "Pending" || label == "Failed")) open = i;
    }
    std::string meta;
    if (total > 0) meta = std::to_string(done) + " of " + std::to_string(total) + " done";
    if (failed > 0) meta += " \xc2\xb7 " + std::to_string(failed) + " failed";
    kit::sectionHeader("Plan", "plan_board", meta.empty() ? nullptr : meta.c_str());
    if (!plan.title.empty() && plan.title != "Plan") {
        ImGui::TextWrapped("%s", plan.title.c_str());
        if (!plan.summary.empty()) kit::itemTooltip(plan.summary.c_str());
        kit::gapRow();
    }
    if (total > 0) {
        kit::progressBar((float)done / (float)total, nullptr,
                         failed > 0 ? kit::Tone::Warn : kit::Tone::Ok, metrics::px(4.0f));
        kit::gapRow();
    }

    // A long plan shows the steps around the one being worked on.
    static bool s_all = false;
    int first = 0, last = total;
    if (!s_all && total > kPlanRows) {
        first = std::clamp((open < 0 ? total : open) - 2, 0, total - kPlanRows);
        last = first + kPlanRows;
    }
    PbEdit edit = PbEdit::None;
    int at = -1;
    for (int i = first; i < last; ++i) {
        ImGui::PushID(i);   // positional: item ids are not guaranteed unique
        const PbEdit e = pbDrawItem(st, plan, i);
        ImGui::PopID();
        if (e != PbEdit::None) { edit = e; at = i; }
    }
    if (at >= 0) {
        PlanItem& it = plan.items[(size_t)at];
        const std::string name = it.title.empty() ? it.id : it.title;
        if (edit == PbEdit::Remove) {
            plan.items.erase(plan.items.begin() + at);
            pbAfterEdit(st, "removed '" + name + "'");
        } else {
            std::swap(it, plan.items[(size_t)(edit == PbEdit::Up ? at - 1 : at + 1)]);
            pbAfterEdit(st, "moved '" + name + (edit == PbEdit::Up ? "' up" : "' down"));
        }
        pbDropRename();
    }

    kit::gapRow();
    if (kit::secondaryButton("+ Add step")) {
        PlanItem it;
        it.id = "user:" + std::to_string(++s_itemCtr);
        it.title = "New step";
        it.status = "pending";
        it.kind = "task";
        plan.items.push_back(it);
        plan.revision += 1;
        s_all = true;   // the new step is at the end, which a folded list may hide
        s_renameIdx = (int)plan.items.size() - 1;
        s_renameFocus = true;
        std::snprintf(s_renameBuf, sizeof(s_renameBuf), "%s", "New step");
        pbAfterEdit(st, "added an item");
    }
    if (total > kPlanRows) ImGui::SameLine();
    pbShowAll(s_all, total, kPlanRows);
    // Where the last edit went: sent to the current run, or held for the next message.
    if (ImGui::GetTime() < s_noteUntil && !s_noteText.empty())
        kit::inlineStatus(s_noteText.c_str(), kit::Tone::Info);
}

void drawCheckpointsSection(AppState& st) {
    pbPollTimeline(st);
    if (s_tl.cps.empty()) return;
    kit::gapSection();
    static bool s_open = false, s_all = false;
    if (kit::cardBegin("##checkpoints", "Checkpoints", "history", &s_open)) {
        kit::dimText("Take the document back to how it was before a run or a change by the AI.");
        kit::gapRow();
        const double now = ImGui::GetTime();
        if (now > s_tl.confirmUntil) s_tl.confirmId.clear();
        const int total = (int)s_tl.cps.size();
        const int shown = s_all ? total : std::min(total, kCheckpointRows);
        const PbCheckpoint* restore = nullptr;
        for (int i = 0; i < shown; ++i) {   // newest first
            const PbCheckpoint& cp = s_tl.cps[(size_t)(total - 1 - i)];
            const bool armed = !cp.id.empty() && s_tl.confirmId == cp.id;
            const char* label = armed ? "Confirm?" : "Restore";
            const float btnW = ImGui::CalcTextSize(label).x +
                               ImGui::GetStyle().FramePadding.x * 2.0f;
            std::string when = cp.kind == "tool" ? "Before a change" : "Before a run";
            if (!cp.when.empty()) when += " \xc2\xb7 " + pbShortTime(cp.when);
            if (cp.turn >= 0) when += " \xc2\xb7 run " + std::to_string(cp.turn);
            kit::RowStyle row;
            row.secondary = when.c_str();
            row.actionsW = btnW + metrics::U(1.5f);
            ImGui::PushID(i);
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const float w = ImGui::GetContentRegionAvail().x;
            ImGui::SetNextItemAllowOverlap();
            kit::row("##checkpoint", cp.label.empty() ? "Checkpoint" : cp.label.c_str(), row);
            const ImVec2 after = ImGui::GetCursorScreenPos();
            const float rowH = ImGui::GetItemRectSize().y;
            ImGui::SetCursorScreenPos(ImVec2(p0.x + w - kit::padX() - btnW,
                                             p0.y + (rowH - ImGui::GetFrameHeight()) * 0.5f));
            if (kit::secondaryButton(label, !s_aiVc.busy && !cp.id.empty(),
                                     "This checkpoint can't be restored right now.")) {
                if (armed) restore = &cp;
                s_tl.confirmId = armed ? std::string() : cp.id;
                s_tl.confirmUntil = now + 4.0;
            }
            ImGui::SetCursorScreenPos(after);
            ImGui::PopID();
        }
        pbShowAll(s_all, total, kCheckpointRows);
        if (restore) {
            aiVcRollback(st, restore->id, "Restored checkpoint");
            s_tl.lastFetch = 0.0;   // show the new list within the next request window
        }
    }
    kit::cardEnd();
}

nlohmann::json planBoardSerialize(const AppState& st, const std::string& convId) {
    nlohmann::json out = nlohmann::json::object();
    out["conv_id"] = convId;
    out["present"] = false;
    const std::vector<ChatMsg>* msgs = pbMsgsForConv(st, convId);
    if (!msgs) return out;
    const PlanState* plan = nullptr;
    for (auto it = msgs->rbegin(); it != msgs->rend(); ++it)
        if (it->planState.present) { plan = &it->planState; break; }
    if (!plan) return out;
    out["present"] = true;
    out["plan"] = pbPlanToJson(*plan);
    return out;
}

void planBoardApply(AppState& st, const std::string& convId, const nlohmann::json& j) {
    std::vector<ChatMsg>* msgs = pbMsgsForConv(st, convId);
    if (!msgs) return;
    if (!j.is_object() || !j.value("present", false)) return;
    auto pj = j.find("plan");
    if (pj == j.end() || !pj->is_object()) return;
    PlanState ps = parsePlanState(*pj);
    if (!ps.present) return;
    // Newest plan-carrying message wins (same rule the live view uses).
    for (auto it = msgs->rbegin(); it != msgs->rend(); ++it)
        if (it->planState.present) { it->planState = std::move(ps); return; }
    // No carrier: attach to the last assistant turn so the plan still surfaces.
    for (auto it = msgs->rbegin(); it != msgs->rend(); ++it)
        if (!it->fromUser) { it->planState = std::move(ps); return; }
    ChatMsg m;
    m.fromUser = false;
    m.planState = std::move(ps);
    msgs->push_back(std::move(m));
}

std::string planBoardTakeEditsForTurn(AppState& st, const std::string& convId) {
    if (s_pendingPlanEdits.erase(convId) == 0) return std::string();
    const std::vector<ChatMsg>* msgs = pbMsgsForConv(st, convId);
    if (!msgs) return std::string();
    for (auto it = msgs->rbegin(); it != msgs->rend(); ++it)
        if (it->planState.present)
            return "The user edited the plan since the last run.\n" +
                   pbPlanAsText(it->planState);
    return std::string();
}

}  // namespace ui
