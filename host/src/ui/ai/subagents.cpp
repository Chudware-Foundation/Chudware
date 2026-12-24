// See subagents.h. The list merges three sources:
//   - the run's own trace (agent_dag): every sub-agent the live run names, with status and steps;
//   - Chudware's sub-agent registry (subagent_list): sub-agents with pause / resume controls;
//   - the chats on disk next to the session's journal: sub-agents of earlier turns.
// A chat is read from the sub-agent's journal (omp_transcript.h) on a background thread, only the
// bytes written since the last read. A registry sub-agent's chat comes from subagent_transcript.
// Where neither exists (the web app, a trimmed session) the steps the trace kept stand in.
#include "ui/ai/subagents.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <future>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include "imgui.h"
#include "imgui_internal.h"

#include "core/app_state.h"
#ifdef __EMSCRIPTEN__
#include "core/jobs.h"
#endif
#include "ui/ai/agent_dag.h"
#include "ui/ai/omp_transcript.h"
#include "ui/anim.h"
#include "ui/copilot/agent_text.h"
#include "ui/copilot/copilot.h"
#include "ui/copilot/copilot_internal.h"
#include "ui/copilot/tool_phrase.h"
#include "ui/metrics.h"
#include "ui/omp_session_actions.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"

namespace ui {
namespace {

namespace fs = std::filesystem;
using Item = omp_transcript::Item;

constexpr const char* kLogRegion = "aiws.subchat";
constexpr double kReadLiveS = 1.0;      // how often a working sub-agent's chat is read on
constexpr double kReadIdleS = 5.0;
constexpr double kListS     = 4.0;      // registry and disk listing
constexpr double kConfirmS  = 4.0;      // how long "Stop" waits for its second click

std::string trimmed(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    return a == s.npos ? std::string() : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}
std::string firstLine(const std::string& s) {
    const std::string t = trimmed(s);
    return t.substr(0, t.find('\n'));
}
// "Tool call · add_features" as "Building geometry".
std::string plainStep(const std::string& s) {
    static const std::string kCall = "Tool call \xc2\xb7 ";
    return s.rfind(kCall, 0) == 0 ? toolPhrase(s.substr(kCall.size()), {}, true).title : s;
}
bool liveStatusName(const std::string& s) {
    return s == "running" || s == "pending" || s == "approved" || s == "in_progress" ||
           s == "waiting" || s == "paused";
}

// ---- the registry -------------------------------------------------------------------------------

struct Record {
    std::string id, role, brief, status, note, model, parent, owner;
    double created = 0.0, updated = 0.0;
    bool paused = false;
};
struct Registry {
    std::vector<Record> records;
    std::string key, dir;               // the project they were listed for
    unsigned long long generation = 0;  // a reply for an earlier project is dropped
    bool pending = false;
    double at = -1.0e9;
};
Registry s_reg;

// Epoch seconds from the registry's ISO-8601 UTC stamps; 0 when it does not parse.
double isoEpoch(const std::string& iso) {
    int Y, M, D, h, m, s;
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) != 6) return 0.0;
    std::tm tm{};
    tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
    tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = s;
#ifdef _WIN32
    const time_t t = _mkgmtime(&tm);
#else
    const time_t t = timegm(&tm);
#endif
    return t < 0 ? 0.0 : (double)t;
}

bool ownedBy(const Record& r, const std::string& conv) {
#ifdef __EMSCRIPTEN__
    return !r.owner.empty() && cellAgentSessionHandle(conv) == r.owner;
#else
    return !r.owner.empty() && r.owner == conv;
#endif
}

void pollRegistry(AppState& st) {
    const std::string dir = convProjectDir(st);
    const std::string key = convProjectKey(dir);
    if (key != s_reg.key) {
        const auto generation = s_reg.generation + 1;
        s_reg = Registry{};
        s_reg.generation = generation;
        s_reg.key = key;
        s_reg.dir = dir;
    }
    const double now = ImGui::GetTime();
    if (key.empty() || !st.workerStarted || s_reg.pending || now - s_reg.at < kListS) return;
    s_reg.pending = true;
    s_reg.at = now;
    st.rpc.call("subagent_list", {{"project_dir", dir}, {"limit", 500}},
                [generation = s_reg.generation](const core::RpcResult& r) {
        if (generation != s_reg.generation) return;
        s_reg.pending = false;
        // Busy or failed: keep the last list and ask again at the next period.
        if (!r.ok || !r.result.value("ok", false)) return;
        s_reg.records.clear();
        const auto rows = r.result.find("sessions");
        if (rows == r.result.end() || !rows->is_array()) return;
        for (const auto& s : *rows) {
            if (!s.is_object()) continue;
            Record o;
            o.id      = s.value("id", "");
            o.role    = s.value("role", "");
            o.brief   = s.value("brief", "");
            o.status  = s.value("status", "");
            o.note    = s.value("status_note", "");
            o.model   = s.value("model", "");
            o.parent  = s.value("parent_node_id", "");
            o.owner   = s.value("session_id", "");
            o.created = isoEpoch(s.value("created_ts", ""));
            o.updated = isoEpoch(s.value("updated_ts", ""));
            o.paused  = s.value("paused", false);
            if (!o.id.empty()) s_reg.records.push_back(std::move(o));
        }
    });
}

// ---- background file work -----------------------------------------------------------------------

struct Past { std::string id; double at = 0.0; };
struct FileResult {
    unsigned long long chat = 0;        // which chat asked; 0 = the listing
    std::string conv;
    bool found = false;
    omp_transcript::Chunk chunk;
    std::vector<Past> past;
};
std::future<FileResult> s_file;         // one job at a time

double fileEpoch(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return 0.0;
    const auto sys = t - fs::file_time_type::clock::now() + std::chrono::system_clock::now();
    return std::chrono::duration<double>(sys.time_since_epoch()).count();
}

// Every sub-agent chat kept next to `session`.
std::vector<Past> listChats(const fs::path& session) {
    std::vector<Past> out;
    if (session.empty() || session.extension() != ".jsonl") return out;
    fs::path root = session;
    root.replace_extension();
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(
             root, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator() && out.size() < 512; it.increment(ec)) {
        if (it.depth() > 8) it.disable_recursion_pending();
        std::error_code fe;
        if (it->path().extension() != ".jsonl" || !it->is_regular_file(fe)) continue;
        const std::string id = it->path().stem().u8string();
        if (omp_transcript::validId(id)) out.push_back({id, fileEpoch(it->path())});
    }
    std::sort(out.begin(), out.end(), [](const Past& a, const Past& b) { return a.at < b.at; });
    return out;
}

struct Listing {
    std::string conv;
    std::vector<Past> past;
    double at = -1.0e9;
};
Listing s_disk;

// ---- the chat being read ------------------------------------------------------------------------

struct Sent {
    enum class State { Sending, Waiting, Failed, ViaMain };
    unsigned long long uid = 0;
    std::string text;
    State state = State::Sending;
    std::string error;
};
// What the user wrote to one sub-agent; outlives leaving and re-opening its chat.
struct Outbox {
    std::vector<char> draft;
    int generation = 0;        // a fresh input widget after every send
    std::vector<Sent> sent;
};
std::unordered_map<std::string, Outbox> s_outbox;   // conversation \x1f sub-agent

struct Chat {
    unsigned long long serial = 0;      // fences replies and file reads of an earlier selection
    std::string conv, id;
    SubagentInfo info;                  // as last listed: the chat stays open when the list moves on
    std::vector<ChatMsg> msgs;
    enum class Source { None, Journal, Registry, Steps } source = Source::None;
    uint64_t next = 0;                  // journal: first unread byte
    double readAt = -1.0e9;
    bool answered = false;              // the first look for a chat has come back
    bool reading = false;
    unsigned long long rows = 0;        // names the rows built so far
    size_t registryRead = 0;            // registry: messages already shown
    unsigned long long stepsRev = 0;    // steps: what the shown rows were built from
    std::string error;
    bool controlPending = false;
    double confirmStop = -1.0e9;
};
Chat s_chat;
unsigned long long s_serial = 0, s_sentUid = 0;
std::vector<SubagentInfo> s_infos;

Outbox& outbox() {
    Outbox& box = s_outbox[s_chat.conv + '\x1f' + s_chat.id];
    if (box.draft.empty()) chatInputLoad(box.draft, {});   // the input edits in place: needs room
    return box;
}

void resetTranscript() {
    s_chat.msgs.clear();
    s_chat.next = 0;
    s_chat.rows = 0;
    s_chat.registryRead = 0;
    s_chat.stepsRev = 0;
}

// The sub-agent's turn that new rows belong to; a message from the user starts a new one.
ChatMsg& openTurn(double ts, const std::string& model) {
    std::vector<ChatMsg>& msgs = s_chat.msgs;
    if (msgs.empty() || msgs.back().fromUser) {
        ChatMsg m;
        m.ts = ts > 0.0 ? ts : msgs.empty() ? 0.0 : msgs.back().ts;
        msgs.push_back(std::move(m));
    }
    ChatMsg& m = msgs.back();
    if (m.model.empty()) m.model = model;
    if (ts > 0.0) m.lastEventTs = ts;
    return m;
}

void addRow(ChatMsg& m, ActivityItem row) {
    row.revision = 1;
    m.uiActivityDirtyFrom = std::min(m.uiActivityDirtyFrom, m.activity.size());
    m.activity.push_back(std::move(row));
}

void addProse(ChatMsg& m, const std::string& text) {
    ActivityItem row;
    row.rowKind = 2;
    row.stage = "stream:out";
    row.title = "Output";
    row.status = "done";
    if (!m.text.empty()) m.text += "\n\n";
    row.tokensIn = (int)m.text.size();   // where this piece starts in the turn's full reply
    row.detail = text;
    m.text += text;
    addRow(m, std::move(row));
}

void addThought(ChatMsg& m, const std::string& text) {
    ActivityItem row;
    row.rowKind = 2;
    row.stage = "thought:" + std::to_string(s_chat.rows);
    row.title = "Thinking";
    row.status = "done";
    row.detail = text;
    addRow(m, std::move(row));
}

void addMessage(ChatMsg& m, const std::string& key, const std::string& from, const std::string& text,
                double ts) {
    ActivityItem row;
    row.rowKind = 7;
    row.stage = "msg:irc:" + key;
    row.title = from;
    row.reason = s_chat.info.name;
    row.detail = text;
    row.status = "done";
    row.eventTs = ts;
    addRow(m, std::move(row));
}

void addTool(ChatMsg& m, const std::string& callId, const std::string& tool,
             const std::string& intent, const std::string& args, double ts) {
    ActivityItem row;
    row.rowKind = 3;
    row.stage = "tool:" + (callId.empty() ? std::to_string(s_chat.rows) : callId);
    row.title = tool.empty() ? "tool" : tool;
    row.reason = intent;
    row.detail = args;
    row.status = "running";
    row.startedTs = row.eventTs = ts;
    addRow(m, std::move(row));
}

// The words the user sent have reached the sub-agent: its chat shows them from here on.
bool takeSent(const std::string& text) {
    std::vector<Sent>& sent = outbox().sent;
    for (auto it = sent.begin(); it != sent.end(); ++it) {
        if (it->state == Sent::State::ViaMain || text.find(it->text) == text.npos) continue;
        sent.erase(it);
        return true;
    }
    return false;
}

void append(const Item& in) {
    ++s_chat.rows;
    const std::string text = foldToAtlasGlyphs(trimmed(in.text));
    using Kind = Item::Kind;
    const bool words = in.kind == Kind::UserText || in.kind == Kind::AgentText ||
                       in.kind == Kind::Message;
    const bool mine = words && takeSent(in.text);
    if (mine || in.kind == Kind::UserText) {
        if (!s_chat.msgs.empty()) s_chat.msgs.back().running = false;
        ChatMsg m;
        m.fromUser = true;
        m.ts = in.ts > 0.0 ? in.ts : s_chat.msgs.empty() ? 0.0 : s_chat.msgs.back().ts;
        m.text = text;
        s_chat.msgs.push_back(std::move(m));
        return;
    }
    if (in.kind == Kind::ToolResult) {
        for (auto m = s_chat.msgs.rbegin(); m != s_chat.msgs.rend(); ++m)
            for (size_t i = m->activity.size(); i-- > 0;) {
                ActivityItem& row = m->activity[i];
                if (row.rowKind != 3 || row.stage != "tool:" + in.callId) continue;
                row.status = in.error ? "fail" : "done";
                if (in.ts > row.startedTs && row.startedTs > 0.0)
                    row.durationMs = (int)std::min((in.ts - row.startedTs) * 1000.0, 2.0e9);
                if (in.error && !text.empty()) row.detail += "\n\x1e" "ERR\x1e\n" + text;
                ++row.revision;
                m->uiActivityDirtyFrom = std::min(m->uiActivityDirtyFrom, i);
                if (in.ts > 0.0) m->lastEventTs = in.ts;
                ++m->revision;
                chatLogMessageChanged(*m);
                return;
            }
        return;
    }
    ChatMsg& m = openTurn(in.ts, in.model);
    switch (in.kind) {
        case Kind::AgentText:
            addMessage(m, std::to_string(s_chat.rows), "Main agent", text, in.ts);
            break;
        case Kind::Message:
            addMessage(m, in.callId.empty() ? std::to_string(s_chat.rows) : in.callId,
                       foldToAtlasGlyphs(in.from), text, in.ts);
            break;
        case Kind::Thinking: addThought(m, text); break;
        case Kind::ToolCall:
            addTool(m, in.callId, foldToAtlasGlyphs(in.tool), foldToAtlasGlyphs(in.intent),
                    foldToAtlasGlyphs(in.args), in.ts);
            break;
        default: addProse(m, text); break;
    }
    ++m.revision;
    chatLogMessageChanged(m);
}

// The last turn runs while the sub-agent does; a call it never finished is not still running.
void settleTurn() {
    if (s_chat.msgs.empty()) return;
    const bool live = s_chat.info.live && !s_chat.info.paused;
    ChatMsg& m = s_chat.msgs.back();
    if (m.fromUser) {
        if (!live) return;
        openTurn(0.0, s_chat.info.model);
        s_chat.msgs.back().lastEventTs = chatNowEpoch();
    }
    ChatMsg& last = s_chat.msgs.back();
    if (last.running == live) return;
    last.running = live;
    last.liveStatus = live ? "Working" : "";
    if (!live)
        for (size_t i = 0; i < last.activity.size(); ++i)
            if (last.activity[i].status == "running") {
                last.activity[i].status = "stopped";
                ++last.activity[i].revision;
                last.uiActivityDirtyFrom = std::min(last.uiActivityDirtyFrom, i);
            }
    ++last.revision;
    chatLogMessageChanged(last);
}

// ---- where the chat comes from ------------------------------------------------------------------

fs::path sessionJournal(const std::string& conv) {
#ifndef __EMSCRIPTEN__
    if (const OmpSessionLink* link = ompSessionLink(conv); link && !link->sessionFile.empty())
        return fs::u8path(link->sessionFile);
#endif
    (void)conv;
    return {};
}

void collectFileJob() {
    if (!s_file.valid() || s_file.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    FileResult r = s_file.get();
    if (!r.chat) {
        s_disk.conv = std::move(r.conv);
        s_disk.past = std::move(r.past);
        return;
    }
    if (r.chat != s_chat.serial) return;
    s_chat.reading = false;
    s_chat.answered = true;
    if (!r.found || !r.chunk.readable) return;
    if (s_chat.source != Chat::Source::Journal || r.chunk.restarted) resetTranscript();
    s_chat.source = Chat::Source::Journal;
    for (const Item& item : r.chunk.items) append(item);
    s_chat.next = r.chunk.next;
}

void startFileJob(AppState& st) {
#ifdef __EMSCRIPTEN__
    (void)st;
    s_chat.answered = true;
#else
    if (s_file.valid()) return;
    const std::string conv = st.activeConvId();
    const double now = ImGui::GetTime();
    if (!s_chat.id.empty() && now - s_chat.readAt >= (s_chat.info.live ? kReadLiveS : kReadIdleS)) {
        s_chat.readAt = now;
        const fs::path session = sessionJournal(conv);
        if (session.empty()) { s_chat.answered = true; return; }
        s_chat.reading = true;
        const uint64_t from = s_chat.source == Chat::Source::Journal ? s_chat.next : 0;
        s_file = std::async(std::launch::async,
                            [session, from, id = s_chat.id, serial = s_chat.serial] {
            FileResult r;
            r.chat = serial;
            const fs::path path = omp_transcript::journalPath(session, id);
            r.found = !path.empty();
            if (r.found) r.chunk = omp_transcript::readFrom(path, from);
            return r;
        });
        return;
    }
    if (conv != s_disk.conv || now - s_disk.at >= kListS) {
        s_disk.at = now;
        const fs::path session = sessionJournal(conv);
        if (session.empty()) { s_disk.conv = conv; s_disk.past.clear(); return; }
        s_file = std::async(std::launch::async, [session, conv] {
            FileResult r;
            r.conv = conv;
            r.past = listChats(session);
            return r;
        });
    }
#endif
}

void readRegistryChat(AppState& st) {
    const double now = ImGui::GetTime();
    if (!st.workerStarted || s_chat.reading || now - s_chat.readAt < kReadLiveS * 2.0) return;
    s_chat.readAt = now;
    s_chat.reading = true;
    st.rpc.call("subagent_transcript", {{"subagent_id", s_chat.id}, {"project_dir", s_reg.dir}},
                [serial = s_chat.serial](const core::RpcResult& r) {
        if (serial != s_chat.serial) return;
        s_chat.reading = false;
        if (core::workerLaneBusy(r)) return;   // keep what is shown
        s_chat.answered = true;
        if (!r.ok || !r.result.value("ok", false)) {
            s_chat.error = userFacingRpcError(r, "This chat isn't available right now.");
            return;
        }
        s_chat.error.clear();
        const auto rows = r.result.find("messages");
        if (rows == r.result.end() || !rows->is_array()) return;
        std::vector<Item> items;
        for (const auto& row : *rows) {
            if (!row.is_object() || row.value("queued", false)) continue;
            const std::string who = row.value("who", "");
            Item item;
            item.text = row.value("text", "");
            item.kind = who == "subagent" ? Item::Kind::Text
                      : who == "system"   ? Item::Kind::Message
                      : items.empty()     ? Item::Kind::AgentText   // the task it was given
                                          : Item::Kind::UserText;
            if (who == "system") item.from = "Chudware";
            items.push_back(std::move(item));
        }
        if (s_chat.source != Chat::Source::Registry || items.size() < s_chat.registryRead)
            resetTranscript();
        s_chat.source = Chat::Source::Registry;
        for (size_t i = s_chat.registryRead; i < items.size(); ++i) append(items[i]);
        s_chat.registryRead = items.size();
    });
}

// No chat to read: show the steps the run's trace kept.
void readSteps(AppState& st) {
    static std::vector<AgentTraceStep> steps;
    agentTraceRecentSteps(st, s_chat.conv, s_chat.id, 400, steps);
    unsigned long long rev = steps.size();
    for (const AgentTraceStep& s : steps) rev = rev * 1099511628211ull ^ (s.uid + s.rev);
    if (steps.empty() || rev == s_chat.stepsRev) return;
    resetTranscript();
    s_chat.source = Chat::Source::Steps;
    s_chat.stepsRev = rev;
    for (const AgentTraceStep& s : steps) {
        Item item;
        item.ts = s.ts;
        item.model = s_chat.info.model;
        if (s.kind == "Tool call") {
            item.kind = Item::Kind::ToolCall;
            item.callId = std::to_string(s.uid);
            item.tool = s.title;
            item.intent = s.target;
            item.args = s.detail;
            append(item);
            if (s.status == "running") continue;
            item.kind = Item::Kind::ToolResult;
            item.error = s.status == "failed";
            item.text = s.error;
            if (s.durationMs > 0) item.ts += s.durationMs / 1000.0;
            append(item);
            continue;
        }
        item.kind = s.kind == "Reply" ? Item::Kind::Text : Item::Kind::Thinking;
        item.text = !s.detail.empty() ? s.detail : s.title;
        if (s.kind != "Reply" && s.kind != "Thinking") item.text = s.kind + ": " + item.text;
        if (!trimmed(item.text).empty()) append(item);
    }
}

// ---- the list -----------------------------------------------------------------------------------

void buildInfos(AppState& st, const std::string& conv) {
    static std::vector<AgentTraceAgent> trace;
    agentTraceSubagents(st, conv, trace);
    s_infos.clear();
    std::unordered_set<std::string> seen;
    auto record = [&](const std::string& id) -> const Record* {
        for (const Record& r : s_reg.records) if (r.id == id) return &r;
        return nullptr;
    };
    for (const AgentTraceAgent& a : trace) {
        SubagentInfo o;
        o.id = a.id;           o.parent = a.parent;   o.name = a.name;
        o.task = a.brief;      o.model = a.model;     o.note = a.note;
        o.status = a.status;   o.lastStep = plainStep(a.lastStep);
        o.startTs = a.startTs; o.endTs = a.endTs > 0.0 ? a.endTs : a.lastStepTs;
        o.tools = a.toolCount; o.fails = a.failCount; o.depth = a.depth;
        o.usage = a.usage;
        if (o.model.empty()) o.model = a.usage.model;
        o.live = a.status == "running" || a.status == "pending";
        // The run's own outcome wins over the registry's last snapshot; its controls are kept.
        if (const Record* r = record(a.id)) {
            o.managed = true;
            o.paused = o.live && r->paused;
            if (o.paused) o.status = "paused";
            if (o.task.empty()) o.task = r->brief;
            if (o.model.empty()) o.model = r->model;
        }
        seen.insert(o.id);
        s_infos.push_back(std::move(o));
    }
    for (const Record& r : s_reg.records) {
        if (!ownedBy(r, conv) || !seen.insert(r.id).second) continue;
        SubagentInfo o;
        o.id = r.id;           o.parent = r.parent;   o.name = r.role.empty() ? r.id : r.role;
        o.task = r.brief;      o.model = r.model;     o.note = r.note;
        o.managed = true;
        o.live = liveStatusName(r.status);
        o.paused = o.live && r.paused;
        o.status = o.paused ? "paused" : r.status;
        o.startTs = r.created; o.endTs = o.live ? 0.0 : r.updated;
        s_infos.push_back(std::move(o));
    }
    if (s_disk.conv == conv)
        for (auto it = s_disk.past.rbegin(); it != s_disk.past.rend(); ++it) {
            if (!seen.insert(it->id).second) continue;
            SubagentInfo o;
            o.id = it->id;
            const size_t dot = it->id.rfind('.');
            o.name = dot == it->id.npos ? it->id : it->id.substr(dot + 1);
            if (dot != it->id.npos) o.parent = it->id.substr(0, dot);
            o.status = "done";
            o.endTs = it->at;
            o.earlier = true;
            s_infos.push_back(std::move(o));
        }
}

const SubagentInfo* infoFor(const std::string& id) {
    for (const SubagentInfo& i : s_infos) if (i.id == id) return &i;
    return nullptr;
}

// ---- messages and controls ----------------------------------------------------------------------

Sent* sentFor(Outbox& box, unsigned long long uid) {
    for (Sent& s : box.sent) if (s.uid == uid) return &s;
    return nullptr;
}

void sendToSubagent(AppState& st, const std::string& text) {
    Outbox& box = outbox();
    const std::string key = s_chat.conv + '\x1f' + s_chat.id;
    const unsigned long long uid = ++s_sentUid;
    box.sent.push_back({uid, text, Sent::State::Sending, {}});
    auto settle = [key, uid, name = s_chat.info.name](const core::RpcResult& r, bool delivered) {
        const auto found = s_outbox.find(key);
        Sent* s = found == s_outbox.end() ? nullptr : sentFor(found->second, uid);
        if (!s) return;   // already shown in the chat
        s->state = delivered ? Sent::State::Waiting : Sent::State::Failed;
        if (delivered) return;
        s->error = r.ok ? name + " finished before this arrived."
                        : userFacingRpcError(r, "It could not be sent.");
    };
    if (s_chat.info.managed) {
        st.rpc.call("subagent_steer",
                    {{"subagent_id", s_chat.id}, {"project_dir", s_reg.dir}, {"text", text}},
                    [settle](const core::RpcResult& r) {
            settle(r, r.ok && r.result.value("ok", false));
        });
        return;
    }
    const std::string runId = steerableRunId(st);
    nlohmann::json p = {{"run_id", runId}, {"subagent_id", s_chat.id}, {"text", text}};
    if (const std::string provider = runProvider(st, runId); !provider.empty())
        p["provider"] = provider;
    st.rpc.call("agent_steer", std::move(p), [settle](const core::RpcResult& r) {
        settle(r, r.ok && r.result.value("ok", false) && r.result.value("steered", false));
    });
}

// A sub-agent that has finished takes no message itself; the main agent can pass one on.
void sendThroughMain(AppState& st, const std::string& text) {
    outbox().sent.push_back({++s_sentUid, text, Sent::State::ViaMain, {}});
    const std::string who = s_chat.info.name == s_chat.id
        ? "\"" + s_chat.id + "\"" : "\"" + s_chat.info.name + "\" (" + s_chat.id + ")";
    sendFollowUp(st, "Follow-up for your sub-agent " + who + ":\n\n" + text +
                         "\n\nPass it on to that sub-agent, or start a new one with its result if "
                         "it can no longer answer, and tell me what comes back.");
}

void control(AppState& st, const char* op) {
    if (s_chat.controlPending || !st.workerStarted) return;
    const bool stop = std::string(op) == "stop";
    s_chat.controlPending = true;
    auto done = [&st, serial = s_chat.serial, stop](const core::RpcResult& r) {
        const bool ok = r.ok && r.result.value("ok", false);
        if (serial == s_chat.serial) s_chat.controlPending = false;
        s_reg.at = -1.0e9;   // show the new state now, not at the next period
        if (!ok)
            st.toast(ToastLevel::Warn,
                     userFacingRpcError(r, stop ? "The sub-agent couldn't be stopped."
                                                : "That change couldn't be applied."));
    };
    nlohmann::json p = {{"subagent_id", s_chat.id}};
    if (s_chat.info.managed) {
        p["project_dir"] = s_reg.dir;
        if (stop) p["confirm"] = true;
        else      p["op"] = op;
        st.rpc.call(stop ? "subagent_terminate" : "subagent_control", std::move(p), done);
        return;
    }
    const std::string runId = steerableRunId(st);
    p["run_id"] = runId;
    p["stop"] = true;
    if (const std::string provider = runProvider(st, runId); !provider.empty())
        p["provider"] = provider;
    st.rpc.call("agent_steer", std::move(p), done);
}

// ---- painting -----------------------------------------------------------------------------------

ImVec4 identity() { return kit::toneOn(kit::Tone::Info, chatSurf()); }

kit::Tone statusTone(const SubagentInfo& a) {
    const std::string word = subagentStatusWord(a);
    return word == "Failed"  ? kit::Tone::Err
         : word == "Paused"  ? kit::Tone::Warn
         : word == "Stopped" ? kit::Tone::Neutral
         : a.live            ? kit::Tone::Accent
                             : kit::Tone::Ok;
}

void chevron(ImDrawList* dl, ImVec2 c, float half, ImU32 col) {
    const ImVec2 p[3] = {ImVec2(c.x - half * 0.5f, c.y - half), ImVec2(c.x + half * 0.5f, c.y),
                         ImVec2(c.x - half * 0.5f, c.y + half)};
    dl->AddPolyline(p, 3, col, 0, metrics::stroke(1.5f));
}

// One step of the "Session > Sub-agent" trail. Only a step that leads somewhere is clickable.
bool crumb(const char* id, const std::string& text, float maxW, bool here, const char* tip) {
    const AdaptiveSurface& surf = chatSurf();
    const std::string shown = kit::elide(text.c_str(), maxW);
    const ImVec2 size = ImGui::CalcTextSize(shown.c_str());
    const ImVec2 p = ImGui::GetCursorScreenPos();
    bool clicked = false, hovered = false;
    if (here) {
        ImGui::Dummy(size);
        hovered = ImGui::IsItemHovered();
    } else {
        clicked = ImGui::InvisibleButton(id, ImVec2(std::max(size.x, 1.0f), size.y));
        hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    const ImVec4 ink = here ? surf.textPrimary : hovered ? identity() : surf.textSecondary;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddText(p, ImGui::ColorConvertFloat4ToU32(ink), shown.c_str());
    if (hovered && !here)
        dl->AddLine(ImVec2(p.x, p.y + size.y), ImVec2(p.x + size.x, p.y + size.y),
                    ImGui::ColorConvertFloat4ToU32(ink), metrics::stroke(1.0f));
    if (hovered) kit::tooltip(tip && tip[0] ? tip : text.c_str());
    return clicked;
}

void drawTrail(AppState& st) {
    const Conversation* conv = st.activeConv >= 0 && st.activeConv < (int)st.conversations.size()
        ? &st.conversations[(size_t)st.activeConv] : nullptr;
    // From the session down to this sub-agent, through the sub-agents that started it.
    std::vector<std::pair<std::string, std::string>> trail;   // id, label
    std::string up = s_chat.info.parent;
    for (int guard = 0; guard < 8 && !up.empty() && up != "main"; ++guard) {
        const SubagentInfo* p = infoFor(up);
        if (!p) break;
        trail.insert(trail.begin(), {p->id, p->name});
        up = p->parent;
    }
    trail.insert(trail.begin(), {std::string(), conv && !conv->title.empty() ? conv->title
                                                                             : "New session"});
    const float half = ImGui::GetTextLineHeight() * 0.24f;
    const float gap = metrics::U(2.0f);
    const float avail = ImGui::GetContentRegionAvail().x;
    ImGui::PushFont(st.fonts.medium);
    const float ownW = std::min(ImGui::CalcTextSize(s_chat.info.name.c_str()).x, avail * 0.6f);
    const float each = std::max((avail - ownW) / (float)trail.size() - gap * 2.0f - half,
                                metrics::px(32.0f));
    std::string go;
    bool leave = false;
    for (const auto& [id, label] : trail) {
        ImGui::PushID(id.c_str());
        if (crumb("##crumb", label, each, false,
                  id.empty() ? "Back to this session's main chat" : nullptr)) {
            leave = true;
            go = id;
        }
        ImGui::PopID();
        ImGui::SameLine(0.0f, gap);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float h = ImGui::GetTextLineHeight();
        ImGui::Dummy(ImVec2(half, h));
        chevron(ImGui::GetWindowDrawList(), ImVec2(p.x + half * 0.5f, p.y + h * 0.5f), half,
                ImGui::ColorConvertFloat4ToU32(chatSurf().textTertiary));
        ImGui::SameLine(0.0f, gap);
    }
    crumb("##here", s_chat.info.name, std::max(ImGui::GetContentRegionAvail().x, 1.0f), true,
          nullptr);
    ImGui::PopFont();
    if (leave) viewSubagent(st, go);
}

// Whose chat this is, where it sits and what can be done with it. Tinted in one colour that the
// roster row and the message box share, so the column never passes for the main chat.
void drawBanner(AppState& st) {
    const SubagentInfo& a = s_chat.info;
    const ImVec4 tone = kit::toneVec(kit::Tone::Info);
    const float tint[3] = {tone.x, tone.y, tone.z};
    const ImVec2 top = ImGui::GetCursorScreenPos();
    if (kit::cardBegin("##sub_banner", nullptr, nullptr, nullptr, tint)) {
        const bool canControl = a.live && (a.managed || !steerableRunId(st).empty());
        const double now = ImGui::GetTime();
        const bool confirming = now - s_chat.confirmStop < kConfirmS;
        if (kit::primaryButton("Back to main chat")) viewSubagent(st, {});
        kit::itemTooltip("Esc");
        // Right-aligned: how it is doing, then the controls it has.
        const char* stop = confirming ? "Click again to stop" : "Stop";
        const ImGuiStyle& style = ImGui::GetStyle();
        auto width = [&](const char* label) {
            return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
        };
        std::string word = subagentStatusWord(a);
        if (const double s = subagentElapsed(a); s >= 0.0)
            word += " \xc2\xb7 " + kit::fmtDuration(s);
        float w = ImGui::CalcTextSize(word.c_str()).x + metrics::U(5.5f);   // the chip: padding, dot
        if (a.live) w += width(stop) + style.ItemSpacing.x;
        if (a.live && a.managed) w += width(a.paused ? "Resume" : "Pause") + style.ItemSpacing.x;
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < w) ImGui::NewLine();
        else ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - w);
        const float y = ImGui::GetCursorPosY();
        const float chipH = ImGui::GetTextLineHeight() + metrics::U(1.0f);
        ImGui::SetCursorPosY(y + std::max(0.0f, (ImGui::GetFrameHeight() - chipH) * 0.5f));
        kit::chip(word.c_str(), statusTone(a), true, a.note.empty() ? nullptr : a.note.c_str());
        const char* why = "Its run is not taking controls right now.";
        if (a.live && a.managed) {
            ImGui::SameLine();
            ImGui::SetCursorPosY(y);
            if (kit::secondaryButton(a.paused ? "Resume" : "Pause", !s_chat.controlPending))
                control(st, a.paused ? "resume" : "pause");
        }
        if (a.live) {
            ImGui::SameLine();
            ImGui::SetCursorPosY(y);
            if (kit::dangerButton(stop, canControl && !s_chat.controlPending, why)) {
                if (confirming) control(st, "stop");
                s_chat.confirmStop = confirming ? -1.0e9 : now;
            }
            if (!confirming)
                kit::itemTooltip("Stop this sub-agent only. The main agent keeps going.");
        }
        kit::gapRow();
        drawTrail(st);
        std::string facts = "You are in a sub-agent's chat";
        if (const std::string runs = copilot::subRunUsageLine(a.usage, shortModelName(a.model));
            !runs.empty())
            facts += " \xc2\xb7 " + runs;
        if (a.tools > 0)
            facts += " \xc2\xb7 " + std::to_string(a.tools) +
                     (a.tools == 1 ? " tool call" : " tool calls");
        kit::dimText(facts.c_str());
        if (const std::string task = firstLine(a.task); !task.empty()) {
            const std::string line = "Task: " + task;
            ImGui::TextUnformatted(
                kit::elide(line.c_str(), ImGui::GetContentRegionAvail().x).c_str());
            kit::itemTooltip(a.task.c_str());
        }
    }
    kit::cardEnd();
    // Outlined like the message box and the overview's row, with a solid edge down the left side:
    // visible in the corner of the eye.
    const float round = metrics::cpMenuRowRound();
    ImGui::GetWindowDrawList()->AddRectFilled(
        ImVec2(top.x, top.y + round),
        ImVec2(top.x + metrics::px(3.0f), ImGui::GetItemRectMax().y - round),
        ImGui::ColorConvertFloat4ToU32(tone), metrics::px(1.5f));
    ImVec4 edge = identity();
    edge.w = 0.8f;
    ImGui::GetWindowDrawList()->AddRect(top, ImGui::GetItemRectMax(),
                                        ImGui::ColorConvertFloat4ToU32(edge), round, 0,
                                        metrics::stroke(1.5f));
}

void drawSentList(AppState& st) {
    Outbox& box = outbox();
    size_t drop = box.sent.size();
    std::string again;
    for (size_t i = 0; i < box.sent.size(); ++i) {
        Sent& s = box.sent[i];
        // Nobody will read it any more: it was on its way when the sub-agent finished.
        if (s.state == Sent::State::Waiting && !s_chat.info.live && !s_chat.reading) {
            s.state = Sent::State::Failed;
            s.error = s_chat.info.name + " finished before reading this.";
        }
        ImGui::PushID((int)s.uid);
        const bool failed = s.state == Sent::State::Failed;
        const bool viaMain = s.state == Sent::State::ViaMain;
        if (kit::cardBegin("##sent")) {
            ImGui::TextWrapped("%s", s.text.c_str());
            const std::string where = "Sent. " + s_chat.info.name + " reads it at its next step.";
            kit::inlineStatus(failed    ? s.error.c_str()
                              : viaMain ? "Sent to the main agent, who passes it on."
                              : s.state == Sent::State::Sending ? "Sending\xe2\x80\xa6"
                                                                : where.c_str(),
                              failed ? kit::Tone::Warn : kit::Tone::Info);
            if (failed) {
                if (kit::secondaryButton("Send through the main agent")) { again = s.text; drop = i; }
                ImGui::SameLine();
                if (kit::secondaryButton("Dismiss")) drop = i;
            } else if (viaMain) {
                if (kit::secondaryButton("Open main chat")) { drop = i; viewSubagent(st, {}); }
                ImGui::SameLine();
                if (kit::secondaryButton("Dismiss")) drop = i;
            }
        }
        kit::cardEnd();
        ImGui::PopID();
        if (s_chat.id.empty()) break;   // went back to the main chat
        kit::gapRow();
    }
    if (drop < box.sent.size()) box.sent.erase(box.sent.begin() + (std::ptrdiff_t)drop);
    if (!again.empty()) sendThroughMain(st, again);
}

void drawMessageBox(AppState& st) {
    drawSentList(st);
    if (s_chat.id.empty()) return;
    Outbox& box = outbox();
    const SubagentInfo& a = s_chat.info;
    const bool direct = a.live && (a.managed || !steerableRunId(st).empty());
    const AdaptiveSurface& surf = chatSurf();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    const float pad = metrics::cpMenuRowPadX();
    ImDrawListSplitter split;
    split.Split(dl, 2);
    split.SetCurrentChannel(dl, 1);
    ImGui::Dummy(ImVec2(0.0f, metrics::U(0.5f)));
    ImGui::Indent(pad * 0.5f);
    const std::string hint = "Message " + a.name + "\xe2\x80\xa6";
    const std::string inputId = "##sub_input_" + a.id + "_" + std::to_string(box.generation);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textPrimary);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);   // the panel is the only frame
    bool send = drawChatInput(inputId.c_str(), box.draft, hint.c_str(), 8, pad * 0.5f);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    const std::string text = chatInputText(box.draft);
    const std::string label = direct ? "Send to " + kit::elide(a.name.c_str(), w * 0.3f)
                                     : std::string("Send through main agent");
    const std::string note = direct
        ? "Goes to " + a.name + " only, not to the main chat."
        : a.live ? "Its run is not taking messages, so the main agent passes this on."
                 : a.name + " has finished. The main agent passes this on.";
    const float btnW = ImGui::CalcTextSize(label.c_str()).x +
                       ImGui::GetStyle().FramePadding.x * 2.0f;
    const float inset = ImGui::GetStyle().FramePadding.x * 2.0f;   // under the typed text
    const float room = w - pad * 2.0f - btnW - inset;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + inset);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, surf.textTertiary);
    ImGui::TextUnformatted(kit::elide(note.c_str(), room).c_str());
    ImGui::PopStyleColor();
    kit::itemTooltip(note.c_str());
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::SetCursorScreenPos(ImVec2(p0.x + w - pad - btnW, ImGui::GetCursorScreenPos().y));
    const bool ready = st.workerStarted && !text.empty();
    if (kit::primaryButton((label + "###sub_send").c_str(), ready,
                           st.workerStarted ? "Write a message first."
                                            : "The AI service is still starting."))
        send = true;
    ImGui::Unindent(pad * 0.5f);
    ImGui::Dummy(ImVec2(0.0f, metrics::U(0.5f)));
    const ImVec2 p1(p0.x + w, ImGui::GetCursorScreenPos().y);
    split.SetCurrentChannel(dl, 0);
    constexpr float kRound = 12.0f;   // logical dp, the main composer's corner
    glassPanel(dl, ImRect(p0, p1), GlassLevel::Thin, kRound, surf);
    ImVec4 edge = identity();
    edge.w = 0.8f;
    dl->AddRect(p0, p1, ImGui::ColorConvertFloat4ToU32(edge), metrics::rounding(kRound), 0,
                metrics::stroke(1.5f));
    split.Merge(dl);
    if (!send || !ready) return;
    chatInputLoad(box.draft, {});
    ++box.generation;
    chatLogJumpToBottom(kLogRegion);
    if (direct) sendToSubagent(st, text);
    else sendThroughMain(st, text);
}

}  // namespace

const std::vector<SubagentInfo>& sessionSubagents() { return s_infos; }

const SubagentInfo* viewedSubagent() { return s_chat.id.empty() ? nullptr : &s_chat.info; }

std::string subagentStatusWord(const SubagentInfo& a) {
    if (a.status == "running" || a.status == "in_progress") return "Working";
    if (a.status == "pending" || a.status == "approved" || a.status == "waiting") return "Starting";
    if (a.status == "paused") return "Paused";
    if (a.status == "failed" || a.status == "error") return "Failed";
    if (a.status == "stopped" || a.status == "cancelled" || a.status == "abandoned")
        return "Stopped";
    return "Finished";
}

double subagentElapsed(const SubagentInfo& a) {
    if (a.startTs <= 0.0) return -1.0;
    const double end = a.live ? chatNowEpoch() : a.endTs;
    return end - a.startTs >= 0.05 ? end - a.startTs : -1.0;
}

void viewSubagent(AppState& st, const std::string& id) {
    if (id == s_chat.id && st.activeConvId() == s_chat.conv) return;
    const SubagentInfo* info = infoFor(id);
    s_chat = Chat{};
    s_chat.serial = ++s_serial;
    s_chat.conv = st.activeConvId();
    if (!info) return;
    s_chat.id = id;
    s_chat.info = *info;
    chatLogJumpToBottom(kLogRegion);
}

void subagentsSync(AppState& st) {
    const std::string conv = st.activeConvId();
    if (conv != s_chat.conv) viewSubagent(st, {});   // another session: start at its main chat
    pollRegistry(st);
    collectFileJob();
    buildInfos(st, conv);
    if (!s_chat.id.empty()) {
        if (const SubagentInfo* now = infoFor(s_chat.id)) {
            // A new turn drops the finished ones from its trace; keep what was known about them.
            if (!now->earlier || s_chat.info.earlier) s_chat.info = *now;
            else if (s_chat.info.live) { s_chat.info.live = false; s_chat.info.status = "stopped"; }
        }
        if (s_chat.info.managed && s_chat.source != Chat::Source::Journal) readRegistryChat(st);
        else if (s_chat.answered && s_chat.source != Chat::Source::Journal) readSteps(st);
        settleTurn();
    }
    if (!s_chat.info.managed || s_chat.id.empty()) startFileJob(st);
}

void drawSubagentChat(AppState& st) {
    if (s_chat.id.empty()) return;
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) && !ImGui::GetIO().WantTextInput &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        viewSubagent(st, {});
        return;
    }
    drawBanner(st);
    if (s_chat.id.empty()) return;
    kit::gapRow();

    static float s_boxH = 0.0f;   // measured last frame, like the main composer's reserve
    const float gap = metrics::cpMenuRowGap();
    const float reserve = (s_boxH > 0.0f ? s_boxH : ImGui::GetFrameHeightWithSpacing() * 3.0f) +
                          gap + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    const float logH = std::max(metrics::stroke(1.0f), ImGui::GetContentRegionAvail().y - reserve -
                                                           chatJumpToLatestFooterHeight());
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                        ImVec2(metrics::cpMenuGutter(), metrics::px(8.0f)));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##ai_ws_sublog", ImVec2(0, logH), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NoScrollbar);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    if (!s_chat.msgs.empty()) {
        chatDrawTranscript(st, s_chat.msgs, s_chat.conv + '\x1f' + s_chat.id);
        chatLogStickToBottom(kLogRegion);
    } else if (!s_chat.error.empty()) {
        kit::blockedState("This chat can't be shown", s_chat.error.c_str());
    } else if (!s_chat.answered || s_chat.info.live) {
        kit::spinner(s_chat.answered ? "Waiting for its first words" : "Opening the chat");
    } else {
        kit::emptyState("ai_panel", "No messages kept",
                        "This sub-agent's chat was not saved, so only its result in the main chat "
                        "is left.");
    }
    drawWindowPillScrollbarV(chatSurf());
    ImGui::EndChild();
    chatDrawJumpToLatest(kLogRegion);

    ImGui::Dummy(ImVec2(0, gap));
    ImGui::BeginGroup();
    drawMessageBox(st);
    ImGui::EndGroup();
    s_boxH = ImGui::GetItemRectSize().y;
}

}  // namespace ui
