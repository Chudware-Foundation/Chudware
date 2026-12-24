// CHUDWARE_SHOT=ai_page: the AI page with a working session: its three columns, the session
// overview, a sub-agent's chat (open, message, leave) and documents opening without leaving the
// page. Driven with real mouse input; the sub-agents' chats are journal files written here.
#include "scenarios_internal.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

#include <GLFW/glfw3.h>

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "ai/agent_dag.h"
#include "ai/subagents.h"
#include "copilot/copilot.h"
#include "copilot/copilot_internal.h"
#include "omp_session_actions.h"
#include "ui_audit.h"

namespace scenario_detail {

namespace fs = std::filesystem;

static struct AiPageShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0, since = 0;
    std::string dir, capture, conv;
    fs::path reviewer;            // the live sub-agent's journal
    SceneShotInput input;
    nlohmann::json checks = nlohmann::json::array();
} g_aiPage;

static nlohmann::json entry(const char* role, double ts, nlohmann::json content) {
    return {{"type", "message"},
            {"message", {{"role", role}, {"model", "claude-sonnet-5-6"},
                         {"timestamp", (long long)(ts * 1000.0)}, {"content", std::move(content)}}}};
}
static nlohmann::json text(const char* t) {
    return nlohmann::json::array({{{"type", "text"}, {"text", t}}});
}
static void append(const fs::path& path, std::initializer_list<nlohmann::json> lines) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::app);
    for (const auto& line : lines) out << line.dump() << '\n';
}

// A session on its second request: two earlier turns, a live run and three sub-agents.
static void seedSession(AppState& st) {
    auto& s = g_aiPage;
    const double now = chatNowEpoch();
    ui::ensureConversations(st);
    s.conv = st.activeConvId();
    const fs::path root = fs::absolute(s.dir) / "session";
    const fs::path journal = root / "s1.jsonl";
    append(journal, {{{"type", "session"}, {"id", "s1"}}});
    ui::OmpSessionLink link;
    link.sessionId = "s1";
    link.sessionFile = journal.u8string();
    ui::ompSessionLinkSet(s.conv, link);

    s.reviewer = root / "s1" / "StrengthCheck.jsonl";
    append(s.reviewer, {
        {{"type", "session_init"}, {"task", "Check the bracket"}},
        entry("user", now - 95, text("Check that the 6 mm wall carries 500 N at the hook with a safety "
                                     "factor of at least 2. Report the peak stress and where it is.")),
        entry("assistant", now - 90, nlohmann::json::array({
            {{"type", "thinking"}, {"thinking", "The load goes through the hook root, so the fillet decides."}},
            {{"type", "text"}, {"text", "I'll measure the part first, then run a static study with the load on the hook."}},
            {{"type", "toolCall"}, {"id", "c1"}, {"name", "describe_part"}, {"intent", "Reading the bracket"},
             {"arguments", {{"doc_id", "bracket"}}}}})),
        {{"type", "message"}, {"message", {{"role", "toolResult"}, {"toolCallId", "c1"},
            {"timestamp", (long long)((now - 88) * 1000)}, {"content", text("ok")}}}},
        entry("assistant", now - 60, nlohmann::json::array({
            {{"type", "toolCall"}, {"id", "c2"}, {"name", "run_fea_static"}, {"intent", "Static study, 500 N"},
             {"arguments", {{"doc_id", "bracket"}, {"load_n", 500}}}}})),
        {{"type", "message"}, {"message", {{"role", "toolResult"}, {"toolCallId", "c2"},
            {"timestamp", (long long)((now - 22) * 1000)}, {"content", text("ok")}}}},
        entry("assistant", now - 20, text("Peak stress is 71 MPa at the hook root fillet, a safety factor "
                                          "of 3.9 for 6061-T6. I'm refining the mesh there to confirm it."))});
    append(root / "s1" / "HoleReview.jsonl", {
        entry("user", now - 95, text("Check the mounting holes against M6 clearance.")),
        entry("assistant", now - 70, text("All four holes are 6.6 mm, the normal M6 clearance size."))});
    append(root / "s1" / "Research.jsonl", {
        entry("user", now - 4000, text("Find the usual hook opening for a 25 mm bar.")),
        entry("assistant", now - 3900, text("27 to 28 mm leaves room for a powder coat."))});

    std::error_code ec;
    fs::last_write_time(root / "s1" / "Research.jsonl",
                        fs::file_time_type::clock::now() - std::chrono::hours(1), ec);

    Conversation& conv = st.conversations[(size_t)st.activeConv];
    conv.title = "Wall bracket for the tool rail";
    st.designStarted = true;
    st.chat.clear();
    ChatMsg ask;
    ask.fromUser = true;
    ask.ts = now - 1500;
    ask.text = "Design a wall bracket with a hook for a 25 mm bar.";
    st.chat.push_back(ask);
    ChatMsg done;
    done.ts = now - 1490;
    done.lastEventTs = now - 1300;
    done.model = "claude-opus-5-6";
    done.text = "The bracket is ready: a 6 mm plate, 120 by 80 mm, with four M6 holes and a hook that "
                "opens 28 mm for the bar.\n\n**What to check**\n- The holes sit 12 mm from each edge.\n"
                "- The hook root has a 5 mm fillet.";
    ActivityItem file;
    file.rowKind = 3;
    file.stage = "tool:t0";
    file.title = "export_part";
    file.status = "done";
    file.detail = "\n\x1e" "ART\x1e\nfile\t" + (fs::absolute(s.dir) / "wall-bracket.step").u8string();
    std::ofstream(fs::path(s.dir) / "wall-bracket.step") << "ISO-10303-21;\n";
    done.activity.push_back(file);
    st.chat.push_back(done);
    ask.ts = now - 120;
    ask.text = "Now check it carries 500 N and make the drawing.";
    st.chat.push_back(ask);

    ChatMsg live;
    live.ts = now - 118;
    live.lastEventTs = now;
    live.model = "claude-opus-5-6";
    live.running = true;
    live.liveStatus = "Working";
    live.planState.present = live.planState.fromEvent = true;
    live.planState.shape = "checklist";
    live.planState.title = "Verify and document the bracket";
    live.planState.items = {{"a", "Check the holes against M6 clearance", "", "done", "", "", ""},
                            {"b", "Run a static study at 500 N", "", "running", "", "", ""},
                            {"c", "Make a dimensioned drawing", "", "pending", "", "", ""}};
    st.chat.push_back(std::move(live));
    st.lastContextTokens = 86000;
    st.lastContextWindow = 1000000;
    st.lastContextWindowSource = "probe";

    auto run = st.activeRun();
    {
        std::lock_guard<std::mutex> lock(run->mtx);
        run->runId = "shot-run";
        run->convId = s.conv;
    }
    run->running = true;
    using ui::feedAgentDagEvent;
    feedAgentDagEvent(s.conv, "run_started", {{"run_id", "shot-run"}, {"model", "claude-opus-5-6"}});
    const auto agent = [&](const char* id, const char* name, const char* task) {
        feedAgentDagEvent(s.conv, "agent.spawn", {{"subagent_id", id}, {"id", std::string("sp-") + id},
                                                  {"name", name}, {"brief", task}});
        feedAgentDagEvent(s.conv, "run_started", {{"subagent_id", id}, {"model", "claude-sonnet-5-6"}});
    };
    agent("HoleReview", "Hole review", "Check the mounting holes against M6 clearance.");
    agent("StrengthCheck", "Strength check", "Check that the 6 mm wall carries 500 N at the hook.");
    feedAgentDagEvent(s.conv, "agent.tool_call", {{"id", "m1"}, {"tool_name", "make_drawing"},
                                                  {"target", "Wall bracket"}, {"ok", true}});
    feedAgentDagEvent(s.conv, "agent.tool_call", {{"subagent_id", "StrengthCheck"}, {"id", "c1"},
                                                  {"tool_name", "describe_part"}, {"ok", true}});
    feedAgentDagEvent(s.conv, "agent.tool_call", {{"subagent_id", "StrengthCheck"}, {"id", "c2"},
                                                  {"tool_name", "run_fea_static"}, {"ok", true}});
    feedAgentDagEvent(s.conv, "sub_run", {{"subagent_id", "HoleReview"}, {"status", "completed"},
                                          {"detail", "All four holes are 6.6 mm."}});
}

void aiPageTick(AppState& st) {
    using WS = AppState::Workspace;
    auto& s = g_aiPage;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "ai_page") == 0;
        if (!s.want) return;
        s.dir = "scratch/ai_page_shots";
        fs::remove_all(s.dir);
        fs::create_directories(s.dir);
        s.started = pipingNow();
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    const auto check = [&](const std::string& name, bool ok, nlohmann::json evidence = {}) {
        s.checks.push_back({{"name", name}, {"ok", ok}, {"step", s.step}, {"evidence", evidence}});
        std::printf("[ai-page] %s %s\n", ok ? "PASS" : "FAIL", name.c_str());
        std::fflush(stdout);
        if (!ok) {
            s.checks.back()["items"] = ui::audit::observedItems();
            s.failed = s.done = true;
        }
        return ok;
    };
    if (pipingNow() - s.started > 180.0) { check("timeout", false); return; }
    if (!st.workerStarted || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    const auto next = [&](int settle = 20) { ++s.step; s.settle = settle; s.since = pipingNow(); };
    const auto shoot = [&](const char* name) { s.capture = s.dir + "/" + name + ".png"; };
    const auto click = [&](const nlohmann::json* item) {
        if (s.input.phase) return s.input.click(s.input.point);
        return item && s.input.click(shotPoint(*item));
    };
    // A real item of the page: `label` starts its label, `window` is part of its window's name.
    const auto find = [&](const char* label, const char* window) -> const nlohmann::json* {
        for (const auto& i : ui::audit::observedItems())
            if (i.value("visible", false) && i.value("label", std::string()).rfind(label, 0) == 0 &&
                i.value("window", std::string()).find(window) != std::string::npos)
                return &i;
        return nullptr;
    };
    const auto left = [](const nlohmann::json* i) { return i ? (*i)["rect"][0].get<float>() : -1.0f; };
    const auto waited = [&](double secs) { return pipingNow() - s.since > secs; };
    std::string err;

    switch (s.step) {
    case 0: {
        const auto size = std::getenv("CHUDWARE_WIN_SIZE");
        if (!size) glfwSetWindowSize(st.win, 1720, 1000);
        st.activeWorkspace = WS::AI;
        if (!check("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
                {"params", {{"length", 120.0}, {"width", 80.0}, {"height", 6.0}, {"centered", true}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Hook"},
                {"params", {{"length", 20.0}, {"width", 24.0}, {"height", 60.0}, {"centered", true}}}}}}}));
        if (!check("build_part", r.ok && !r.aicm_path.empty() && st.loadDocMesh(r.aicm_path, err),
                   {{"error", r.error_message}, {"mesh", err}})) return;
        if (!check("a_new_part_keeps_the_ai_page", st.activeWorkspace == WS::AI)) return;
        st.docTabs[(size_t)st.activeTab].title = "Wall bracket";
        seedSession(st);
        next(90); return;
    }
    case 1: {
        const auto* list = find("+ New session", "##ai_ws_sessions");
        const auto* prompt = find("##aiprompt", "##ai_ws_conv");
        const auto* preview = find("##doc_preview", "##ai_ws_view");
        if (!check("sessions_then_chat_then_overview",
                   list && prompt && preview && left(list) < left(prompt) &&
                       left(prompt) < left(preview),
                   {{"sessions", left(list)}, {"chat", left(prompt)}, {"overview", left(preview)}}))
            return;
        for (const char* gone : {"Agents", "Settings", "Usage", "Plan", "Files", "Sessions", "More"})
            if (!check(std::string("no_tab_") + gone,
                       !find(gone, "##ai_ws_view") && !find(gone, "##ai_ws_sessions"))) return;
        if (!check("sub_agents_listed", find("Strength check", "##ai_ws_view") &&
                       find("Hole review", "##ai_ws_view") && find("Research", "##ai_ws_view"))) return;
        shoot("01_overview"); next(); return;
    }
    case 2:
        if (click(find("Strength check", "##ai_ws_view"))) next(90);
        return;
    case 3: {
        const ui::SubagentInfo* a = ui::viewedSubagent();
        if (!check("sub_agent_chat_open", a && a->id == "StrengthCheck" && a->live) ||
            !check("says_where_you_are_and_how_to_leave",
                   find("Back to main chat", "##ai_ws_conv") && find("##crumb", "##ai_ws_conv")) ||
            !check("main_composer_is_gone", !find("##aiprompt", "##ai_ws_conv") &&
                                                find("##sub_input_", "##ai_ws_conv"))) return;
        shoot("02_sub_agent"); next(); return;
    }
    case 4:
        if (click(find("##sub_input_", "##ai_ws_conv"))) next(4);
        return;
    case 5:
        ImGui::GetIO().AddInputCharactersUTF8("Also check 800 N, please.");
        next(6); return;
    case 6:
        if (s.input.key(ImGuiKey_Enter)) next(4);
        return;
    case 7:
        // This run exists only here, so the service answers that it is over.
        if (!find("Send through the main agent", "##ai_ws_conv")) {
            if (waited(20.0)) check("an_undelivered_message_says_so", false);
            return;
        }
        if (!check("an_undelivered_message_says_so", true)) return;
        shoot("03_not_delivered"); next(); return;
    case 8:
        if (click(find("Dismiss", "##ai_ws_conv"))) next();
        return;
    case 9: {
        // What a delivered message and its answer look like in the journal.
        const double now = chatNowEpoch();
        nlohmann::json mine = entry("user", now, text("Also check 800 N, please."));
        mine["message"]["attribution"] = "user";
        append(s.reviewer, {mine, entry("assistant", now + 1, text(
            "At 800 N the peak is 114 MPa, a safety factor of 2.4. The wall is still thick enough."))});
        next(150); return;
    }
    case 10:
        shoot("04_answered"); next(); return;
    case 11:
        if (click(find("Back to main chat", "##ai_ws_conv"))) next(30);
        return;
    case 12:
        if (!check("back_in_the_main_chat", !ui::viewedSubagent() && find("##aiprompt", "##ai_ws_conv")))
            return;
        // Enough to scroll, and the wheel over the chat, to bring out "Jump to latest".
        for (int i = 0; i < 14; ++i) {
            ChatMsg m;
            m.fromUser = i % 2 == 0;
            m.ts = chatNowEpoch() - 1200 + i;
            m.text = m.fromUser ? "Round the outer corners a little more."
                                : "Done. The outer corners are 8 mm now. The hole positions did not "
                                  "change.\n\nThe plate keeps its size, 120 by 80 mm.";
            st.chat.insert(st.chat.begin() + 2 + i, std::move(m));
        }
        next(60); return;
    case 13: {
        const auto* prompt = find("##aiprompt", "##ai_ws_conv");
        if (!prompt) return;
        const ImVec2 p = shotPoint(*prompt);
        ImGui::GetIO().AddMousePosEvent(p.x, p.y - ImGui::GetIO().DisplaySize.y * 0.4f);
        ImGui::GetIO().AddMouseWheelEvent(0.0f, 12.0f);
        next(40); return;
    }
    case 14:
        if (!check("jump_to_latest_offered", find("Jump to latest", "##ai_ws_conv") != nullptr)) return;
        shoot("05_jump"); next(); return;
    case 15:
        if (click(find("Jump to latest", "##ai_ws_conv"))) next(60);
        return;
    case 16:
        if (!check("jump_goes_away_at_the_end", !find("Jump to latest", "##ai_ws_conv"))) return;
        st.makeDrawing();
        next(60); return;
    case 17:
        if (st.activeTab < 0 || st.docTabs[(size_t)st.activeTab].kind != AppState::DocTab::TabKind::Drawing) {
            if (waited(30.0)) check("drawing_opens", false);
            return;
        }
        if (!check("opening_a_drawing_keeps_the_ai_page", st.activeWorkspace == WS::AI)) return;
        next(120); return;
    case 18:
        shoot("06_drawing_preview"); next(4); return;
    case 19: {
        // The rest of the overview: what the session made, what it used, its checkpoints.
        const auto* preview = find("##doc_preview", "##ai_ws_view");
        if (!preview) return;
        const ImVec2 p = shotPoint(*preview);
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        ImGui::GetIO().AddMouseWheelEvent(0.0f, -40.0f);
        next(40); return;
    }
    case 20: {
        // The row of the one file, all of it in view (it is cut off before the scroll).
        const auto* file = find("##hit", "##ai_ws_view");
        if (!check("overview_scrolls_to_the_files",
                   file && (*file)["rect"][3].get<float>() - (*file)["rect"][1].get<float>() >
                               ImGui::GetFrameHeight() * 1.3f)) return;
        shoot("07_files_and_usage"); next(4); return;
    }
    case 21:
        ImGui::GetIO().AddMouseWheelEvent(0.0f, 40.0f);
        next(40); return;
    case 22:
        if (click(find("Open in workspace", "##ai_ws_view"))) next(40);
        return;
    case 23:
        if (!check("open_in_workspace_leaves_the_page", st.activeWorkspace == WS::Drawing)) return;
        st.activeWorkspace = WS::AI;
        glfwSetWindowSize(st.win, 1100, 900);
        next(60); return;
    case 24:
        shoot("08_medium"); next(4); return;
    case 25:
        glfwSetWindowSize(st.win, 820, 900);
        next(60); return;
    case 26:
        shoot("09_narrow"); next(4); return;
    case 27:
        if (click(find("Sessions", ""))) next(20);
        return;
    case 28:
        if (click(find("+ New session", "##ai_ws_sessions"))) next(60);
        return;
    case 29:
        if (!check("a_new_session_starts_empty", st.chat.empty() && !ui::viewedSubagent() &&
                                                     ui::sessionSubagents().empty())) return;
        glfwSetWindowSize(st.win, 1720, 1000);
        next(60); return;
    case 30:
        shoot("10_new_session"); next(4); return;
    default:
        if (const auto run = st.runFor(s.conv)) run->running = false;
        s.done = true;
        return;
    }
}

bool aiPageEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_aiPage;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty()) {
        writeBackbufferPng(s.capture.c_str(), dw, dh, nullptr);
        s.capture.clear();
    }
    done = s.done;
    if (done) {
        writeBackbufferPng((s.dir + "/final.png").c_str(), dw, dh, screenshotPath);
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << nlohmann::json({{"ok", !s.failed}, {"checks", s.checks}}).dump(2) << '\n';
        out.close();
        std::printf("[ai-page] %s, %zu checks\n", s.failed ? "FAIL" : "PASS", s.checks.size());
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    swapScenarioFrame(st.win);
    return true;
}

}  // namespace scenario_detail
