#include "scenarios_internal.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "ui_audit.h"
#include "layout.h"
#include "metrics.h"
#include "copilot/copilot_internal.h"
#include "copilot/image_lightbox.h"
#include "ui/copilot/inline_image_refs.h"
#include "ui/copilot/subrun_usage.h"
#include "util/time_local.h"
#include "../ui_theme.h"
#include "firmware/fw_workspace.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include "stb_image_write.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

namespace scenario_detail {

// ---------- project-scoped chat scenario (CHUDWARE_SHOT=projectchat) ----------
// The selected root (st.workspaceDir) is the sole chat authority. Seeds the shot's PRIVATE session
// store with a Bracket session and a Demo-SpaceX session plus an index whose global `active` and
// polluted `active_by_project` (old builds keyed the on-screen session under the current root)
// both name the Bracket one, then reloads that store under Demo-SpaceX the way startup does.
// Checks, each driven through the real frame loop (Copilot column + Sessions list):
//   startup: the active session reconciles to Demo-SpaceX's own; the rewritten index carries no
//     cross-project entry; Sessions shows Demo-SpaceX.
//   root A/B/C: with a (simulated) run live in Demo-SpaceX's session, selecting Bracket restores
//     Bracket's session and parks the run untouched; an empty root opens a new session there;
//     returning restores the still-running Demo-SpaceX session; Sessions follows each root.
//   outside document: a part saved outside the root opens through File > Open and tab
//     switches between it and an in-root part never move the root, plmProjectPath() or the chat.
//   explicit pick: opening the Bracket session from Sessions keeps it open under Demo-SpaceX
//     without claiming Demo-SpaceX's remembered slot; Sessions still shows the root.
// Root switches assign st.workspaceDir in memory only (no settings save). Refuses to run against
// a named CHUDWARE_SESSIONS_DIR. Captures + projectchat_report.json land in
// scratch/projectchat_shots; a failure exits non-zero.
struct ProjectChatShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, captureWait = 0, outsideTab = -1, insideTab = -1;
    size_t runMsgs = 0;
    double started = 0.0, stepStart = 0.0;
    std::string dir, rootA, rootB, rootC, outsidePath, keyA, keyB, keyC, capture, queued;
    nlohmann::json report;
};
static ProjectChatShot g_pchat;

constexpr const char* kPcSessA = "pc_bracket";
constexpr const char* kPcSessB = "pc_demo_spacex";

static void pchatFail(const std::string& code, const nlohmann::json& evidence) {
    auto& P = g_pchat;
    std::printf("projectchat: FAILED [%s] %s\n", code.c_str(), evidence.dump().c_str());
    std::fflush(stdout);
    P.report["ok"] = false;
    P.report["failure"] = {{"code", code}, {"evidence", evidence}, {"step", P.step}};
    P.failed = P.done = true;
    P.queued.clear();
    P.capture = P.dir + "/projectchat_FAILED.png";
}

static bool pchatCheck(const std::string& name, bool ok, const nlohmann::json& evidence) {
    g_pchat.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("projectchat: %s %s\n", ok ? "PASS" : "FAIL", name.c_str());
    std::fflush(stdout);
    if (!ok) pchatFail(name, evidence);
    return ok;
}

static int pchatConvIndex(const AppState& st, const std::string& id) {
    for (int i = 0; i < (int)st.conversations.size(); ++i)
        if (st.conversations[i].id == id) return i;
    return -1;
}

static std::string pchatActiveKey(const AppState& st) {
    if (st.activeConv < 0 || st.activeConv >= (int)st.conversations.size()) return std::string();
    return ui::convProjectKey(st.conversations[st.activeConv].projectDir);
}

// The index the store holds right now (forces a persist first).
static nlohmann::json pchatActiveByProject(AppState& st) {
    ui::persistChatHistory(st);
    nlohmann::json index = nlohmann::json::object();
    std::ifstream in(ui::chatSessionsDir() + "/index.json");
    if (in) { try { in >> index; } catch (...) {} }
    return index.is_object() ? index.value("active_by_project", nlohmann::json::object())
                             : nlohmann::json::object();
}

static void pchatShowSessions(AppState& st) {
    st.showTaskList = st.showArtifacts = st.showAISettingsOverlay = false;
    st.showSessionsPicker = true;
}

// Root + document + chat state, recorded with every root/document check.
static nlohmann::json pchatState(AppState& st) {
    return {{"workspace_dir", st.workspaceDir}, {"plm_project_path", st.plmProjectPath()},
            {"conv_project_dir", ui::convProjectDir(st)}, {"active_session", st.activeConvId()},
            {"active_session_project_key", pchatActiveKey(st)},
            {"active_tab_path", (st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size())
                                    ? st.docTabs[st.activeTab].path : std::string()}};
}

void projectChatTick(AppState& st) {
    auto& P = g_pchat;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "projectchat") == 0;
        if (!P.want) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::error_code ec;
        P.dir = std::filesystem::absolute(std::string(repo ? repo : ".") + "/scratch/projectchat_shots", ec)
                    .lexically_normal().string();
        std::filesystem::remove_all(P.dir, ec);
        std::filesystem::create_directories(P.dir, ec);
        P.started = P.stepStart = pipingNow();
        P.report = {{"scenario", "projectchat"}, {"ok", false}, {"checks", nlohmann::json::array()},
                    {"captures", nlohmann::json::array()}};
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 600 || pipingNow() - P.stepStart > 180) {
        pchatFail("timeout", {{"step", P.step}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty()) return;
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) { P.capture = P.queued; P.queued.clear(); return; }

    enum { kSettle = 8 };
    auto next = [&](int step, int settle = kSettle) {
        P.step = step; P.settle = settle; P.stepStart = pipingNow();
    };
    auto shoot = [&](const char* name) {
        P.queued = P.dir + "/projectchat_" + name + ".png";
        P.settle = kSettle;
    };
    auto sessionsShow = [&](const std::string& key, const char* name) {
        const ui::SessionsScopeProbe probe = ui::sessionsScopeProbe();
        return pchatCheck(name, probe.drawn && probe.followedKey == key && probe.viewedKey == key,
                          {{"want_key", key}, {"drawn", probe.drawn},
                           {"followed_key", probe.followedKey}, {"viewed_key", probe.viewedKey}});
    };
    auto rootHolds = [&](const char* name) {
        return pchatCheck(name,
                          st.workspaceDir == P.rootB && st.plmProjectPath() == P.rootB &&
                              ui::convProjectDir(st) == P.rootB && st.activeConvId() == kPcSessB,
                          pchatState(st));
    };
    const int idxA = pchatConvIndex(st, kPcSessA), idxB = pchatConvIndex(st, kPcSessB);

    switch (P.step) {
    case 0: {  // seed the private store, then load it under Demo-SpaceX as startup does
        if (std::getenv("CHUDWARE_SESSIONS_DIR")) {
            pchatFail("named_session_store",
                      {{"reason", "projectchat rewrites its session store; unset CHUDWARE_SESSIONS_DIR"}});
            return;
        }
        P.rootA = P.dir + "/Bracket";
        P.rootB = P.dir + "/Demo-SpaceX";
        P.rootC = P.dir + "/Fresh-Project";
        P.outsidePath = P.dir + "/Outside/outside_bracket.step+";
        std::error_code ec;
        for (const auto& d : {P.rootA, P.rootB, P.rootC, P.dir + "/Outside"})
            std::filesystem::create_directories(d, ec);
        P.keyA = ui::convProjectKey(P.rootA);
        P.keyB = ui::convProjectKey(P.rootB);
        P.keyC = ui::convProjectKey(P.rootC);
        const std::string store = ui::chatSessionsDir();
        auto session = [&](const char* id, const char* title, const std::string& project,
                           const char* prompt, const char* reply) {
            const nlohmann::json js = {
                {"id", id}, {"title", title}, {"project", project},
                {"msgs", nlohmann::json::array({{{"u", true}, {"t", prompt}, {"ts", 1.7e9}},
                                                {{"u", false}, {"t", reply}, {"ts", 1.7e9 + 5}}})}};
            std::ofstream(store + "/" + id + ".json", std::ios::trunc) << js.dump(1);
        };
        session(kPcSessA, "Bracket revision", P.rootA, "Thicken the bracket web",
                "The web is now 6 mm.");
        session(kPcSessB, "Demo-SpaceX HPU cooling", P.rootB, "Size the HPU cooling loop",
                "The loop needs 38 L/min.");
        const nlohmann::json index = {
            {"version", 3}, {"active", kPcSessA},
            {"active_by_project", {{P.keyA, kPcSessA}, {P.keyB, kPcSessA}}},
            {"order", nlohmann::json::array({kPcSessB, kPcSessA})}, {"session_seq", 2}};
        std::ofstream(store + "/index.json", std::ios::trunc) << index.dump(1);
        P.report["store"] = store;
        P.report["seeded_index"] = index;
        st.workspaceDir = P.rootB;   // the selected root (in memory only; settings are not saved)
        ui::loadChatHistory(st);
        P.report["loaded_active"] = st.activeConvId();
        std::printf("projectchat: store %s loaded under %s (restored %s)\n", store.c_str(),
                    P.rootB.c_str(), st.activeConvId().c_str());
        std::fflush(stdout);
        next(1);
        return;
    }
    case 1: {  // startup reconciled to the root; the index no longer lets Bracket claim it
        if (!pchatCheck("startup_active_is_root_session",
                        idxA >= 0 && idxB >= 0 && st.activeConvId() == kPcSessB &&
                            pchatActiveKey(st) == P.keyB,
                        pchatState(st)))
            return;
        const nlohmann::json abp = pchatActiveByProject(st);
        if (!pchatCheck("index_active_by_project_clean",
                        abp.size() == 2 && abp.value(P.keyA, std::string()) == kPcSessA &&
                            abp.value(P.keyB, std::string()) == kPcSessB,
                        abp))
            return;
        pchatShowSessions(st);
        next(2);
        return;
    }
    case 2:
        if (!sessionsShow(P.keyB, "sessions_startup_shows_root")) return;
        shoot("01_startup_sessions");
        next(3, 0);
        return;
    case 3: {  // a live turn in Demo-SpaceX's session, then select Bracket as the root
        ChatMsg user;
        user.fromUser = true;
        user.text = "Check the HPU return line velocity";
        ChatMsg reply;
        reply.fromUser = false;
        reply.running = true;
        reply.text = "Checking the return line\xe2\x80\xa6";
        st.chat.push_back(std::move(user));
        st.chat.push_back(std::move(reply));
        st.runFor(kPcSessB)->running.store(true);
        P.runMsgs = st.chat.size();
        st.workspaceDir = P.rootA;
        next(4);
        return;
    }
    case 4: {
        if (!pchatCheck("root_a_restores_its_session",
                        st.activeConvId() == kPcSessA && pchatActiveKey(st) == P.keyA, pchatState(st)))
            return;
        const bool parked = idxB >= 0 && st.convRunning(kPcSessB) &&
                            st.conversations[idxB].msgs.size() == P.runMsgs &&
                            st.conversations[idxB].msgs.back().running;
        if (!pchatCheck("run_parked_not_stopped", parked,
                        {{"running", st.convRunning(kPcSessB)},
                         {"parked_msgs", idxB >= 0 ? st.conversations[idxB].msgs.size() : 0},
                         {"want_msgs", P.runMsgs}}))
            return;
        pchatShowSessions(st);
        next(5);
        return;
    }
    case 5:
        if (!sessionsShow(P.keyA, "sessions_follow_root_a")) return;
        shoot("02_root_bracket");
        st.workspaceDir = P.rootC;
        next(6);
        return;
    case 6: {  // a root with no sessions opens a new one there
        const bool fresh = st.activeConvId() != kPcSessA && st.activeConvId() != kPcSessB &&
                           pchatActiveKey(st) == P.keyC && st.chat.empty();
        if (!pchatCheck("empty_root_opens_new_session", fresh, pchatState(st))) return;
        st.workspaceDir = P.rootB;
        next(7);
        return;
    }
    case 7: {
        if (!pchatCheck("root_b_restores_running_session",
                        st.activeConvId() == kPcSessB && st.convRunning(kPcSessB) &&
                            st.chat.size() == P.runMsgs && st.chat.back().running,
                        pchatState(st)))
            return;
        const nlohmann::json abp = pchatActiveByProject(st);
        if (!pchatCheck("index_each_root_remembers_its_own",
                        abp.value(P.keyA, std::string()) == kPcSessA &&
                            abp.value(P.keyB, std::string()) == kPcSessB && !abp.contains(P.keyC),
                        abp))
            return;
        pchatShowSessions(st);
        next(8);
        return;
    }
    case 8:
        if (!sessionsShow(P.keyB, "sessions_follow_root_b")) return;
        shoot("03_root_demo_running");
        next(9, 0);
        return;
    case 9: {  // an in-root part, then a part saved OUTSIDE the root opened through File > Open
        // File > Open queues until every run is idle. The synthetic run above
        // has already proved parking/restoration; complete it before exercising
        // the normal file pump rather than bypassing that production guard.
        st.runFor(kPcSessB)->running.store(false);
        if (!st.chat.empty()) st.chat.back().running = false;
        auto dim = [](double v) { return nlohmann::json{{"value", v}, {"expr", nullptr}}; };
        nlohmann::json res, ap, sv, cl;
        std::string err;
        if (!st.worker.call("doc_new", {{"kind", "part"}, {"name", "Outside bracket"}}, res, err)) {
            pchatFail("outside_doc_new", {{"error", err}}); return;
        }
        const std::string did = res.value("doc_id", std::string());
        nlohmann::json ops = nlohmann::json::array();
        ops.push_back({{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "Bracket"}, {"suppressed", false},
            {"params", {{"length", dim(40)}, {"width", dim(30)}, {"height", dim(8)}, {"centered", true}}},
            {"refs", nlohmann::json::object()}}}});
        if (!st.worker.call("doc_apply_ops", {{"doc_id", did}, {"base_revision", res.value("revision", 0)},
                                              {"ops", ops}}, ap, err) ||
            !st.worker.call("doc_save", {{"doc_id", did}, {"path", P.outsidePath}}, sv, err)) {
            pchatFail("outside_doc_save", {{"error", err}}); return;
        }
        st.worker.call("doc_close", {{"doc_id", did}}, cl, err);
        if (!st.docMirror.newPart(st.worker, err)) { pchatFail("inside_new_part", {{"error", err}}); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(false);
        P.insideTab = st.activeTab;
        st.requestOpenPath = P.outsidePath;
        next(10, 0);
        return;
    }
    case 10: {  // the outside part is the active document; nothing about the root moved
        const bool open = st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size() &&
                          std::filesystem::path(st.docTabs[st.activeTab].path).filename() ==
                              "outside_bracket.step+";
        if (!open || !st.docMirror.hasDoc() || st.rpc.busy()) return;
        P.outsideTab = st.activeTab;
        if (!rootHolds("outside_open_keeps_root")) return;
        st.switchToTab(P.insideTab);
        next(11);
        return;
    }
    case 11:
        if (st.rpc.busy()) return;
        if (!rootHolds("inside_tab_select_keeps_root")) return;
        st.switchToTab(P.outsideTab);
        next(12);
        return;
    case 12:
        if (st.rpc.busy()) return;
        if (!rootHolds("outside_tab_select_keeps_root")) return;
        pchatShowSessions(st);
        next(13);
        return;
    case 13:
        if (!sessionsShow(P.keyB, "sessions_hold_root_with_outside_doc")) return;
        shoot("04_outside_document");
        next(14, 0);
        return;
    case 14:  // the user explicitly opens Bracket's session from the Sessions list
        if (idxA < 0) { pchatFail("bracket_session_missing", pchatState(st)); return; }
        ui::switchConversation(st, idxA);
        next(15);
        return;
    case 15: {
        if (!pchatCheck("explicit_pick_stays_open",
                        st.activeConvId() == kPcSessA && st.workspaceDir == P.rootB, pchatState(st)))
            return;
        const nlohmann::json abp = pchatActiveByProject(st);
        if (!pchatCheck("explicit_pick_no_cross_project_claim",
                        abp.value(P.keyB, std::string()) == kPcSessB &&
                            abp.value(P.keyA, std::string()) == kPcSessA,
                        abp))
            return;
        pchatShowSessions(st);
        next(16);
        return;
    }
    case 16:
        if (!sessionsShow(P.keyB, "sessions_label_root_not_picked_project")) return;
        shoot("05_explicit_pick");
        next(17, 0);
        return;
    case 17:  // return to the root's session
        if (idxB >= 0) ui::switchConversation(st, idxB);
        P.report["ok"] = true;
        P.done = true;
        P.capture = P.dir + "/projectchat_06_final.png";
        return;
    default:
        return;
    }
}

bool projectChatEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_pchat;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty() && (!st.rpc.busy() || ++P.captureWait > 600)) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        std::printf("projectchat: screenshot -> %s (%dx%d)\n", P.capture.c_str(), dw, dh);
        std::fflush(stdout);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
        P.captureWait = 0;
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (P.done && P.capture.empty()) {
        const std::string path = P.dir + "/projectchat_report.json";
        P.report["seconds"] = pipingNow() - P.started;
        std::ofstream out(path, std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        std::printf("projectchat: report -> %s ok=%d\n", path.c_str(), (int)P.report.value("ok", false));
        std::fflush(stdout);
        if (P.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// CHUDWARE_SHOT=chatstore: saved chats stay in their session files until something needs them
// (ui/copilot/saved_sessions.h). Seeds a private store, then checks what is in memory, that
// opening, changing, renaming, forking and deleting behave as if everything were, and that no
// session file is written without a reason. One tick; a failed check exits non-zero.
void chatStoreTick(AppState& st) {
    static bool done = false;
    const char* mode = std::getenv("CHUDWARE_SHOT");
    if (done || !st.shot || !mode || std::strcmp(mode, "chatstore") != 0 || st.frame < 5) return;
    done = true;
    namespace fs = std::filesystem;
    bool failed = false;
    auto check = [&](const char* name, bool ok) {
        std::printf("chatstore: %s %s\n", ok ? "PASS" : "FAIL", name);
        failed |= !ok;
    };
    auto finish = [&] {
        std::printf("chatstore: %s\n", failed ? "FAILED" : "ok");
        std::fflush(nullptr);
        if (failed) std::_Exit(EXIT_FAILURE);
    };
    if (std::getenv("CHUDWARE_SESSIONS_DIR")) {   // the checks rewrite the store
        check("private_store", false);
        return finish();
    }
    const std::string store = ui::chatSessionsDir();
    auto path = [&](const std::string& id) { return store + "/" + id + ".json"; };
    auto read = [&](const std::string& id) {
        std::ifstream in(path(id), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    auto find = [&](const std::string& id) -> Conversation* {
        const int i = pchatConvIndex(st, id);
        return i < 0 ? nullptr : &st.conversations[i];
    };
    auto onDisk = [&](const std::string& id) { const auto* c = find(id); return c && c->onDisk; };
    auto open = [&](const std::string& id) { ui::switchConversation(st, pchatConvIndex(st, id)); };
    auto tick = [&] { ui::maybePersistChatHistoryDebounced(st, false); };

    const std::vector<std::string> ids = {"cs1", "cs2", "cs3", "cs4", "cs5"};
    for (size_t i = 0; i < ids.size(); ++i) {
        const double ts = 1.7e9 + 100.0 * (double)i;
        nlohmann::json reply = {{"u", false}, {"t", "Done, part " + ids[i] + "."}, {"ts", ts + 5},
                                {"activity", nlohmann::json::array({{{"rk", 3}, {"stage", "tool"},
                                    {"title", "add_features"}, {"status", "done"}}})}};
        std::ofstream(path(ids[i]), std::ios::trunc) << nlohmann::json{
            {"id", ids[i]}, {"title", "Part " + ids[i]}, {"project", store},
            {"msgs", nlohmann::json::array({{{"u", true}, {"t", "Make " + ids[i]}, {"ts", ts}}, reply})}}
            .dump(1);
    }
    std::ofstream(store + "/index.json", std::ios::trunc)
        << nlohmann::json{{"version", 3}, {"active", "cs1"}, {"order", ids}, {"session_seq", 5}}.dump();

    ui::loadChatHistory(st);
    check("files_in_another_form_are_loaded", !onDisk("cs2") && find("cs2")->msgs.size() == 2);
    ui::flushChatPersistence(st);   // brings every file into the app's own form
    std::map<std::string, std::string> before;
    for (const auto& id : ids) before[id] = read(id);

    for (const char* name : {"read_then_left_in_files", "left_in_files_from_the_cache"}) {
        ui::loadChatHistory(st);
        const auto* c = find("cs2");
        check(name, !onDisk("cs1") && onDisk("cs2") && onDisk("cs5") && c->msgs.empty() &&
                        c->diskMsgs == 2 && c->diskLastTs == 1.7e9 + 105 && st.chat.size() == 2);
        ui::flushChatPersistence(st);
    }
    {   // A number only the cache can have given: an unchanged file is not read again.
        const std::string cache = store + "/saved_sessions.cache";
        std::ifstream in(cache);
        auto root = nlohmann::json::parse(in, nullptr, false);
        in.close();
        if (root.is_object() && root.contains("sessions") && root["sessions"].contains("cs3")) {
            root["sessions"]["cs3"]["messages"] = 77;
            std::ofstream(cache, std::ios::trunc) << root.dump();
        }
        ui::loadChatHistory(st);
        check("unchanged_file_is_not_read", onDisk("cs3") && find("cs3")->diskMsgs == 77);
        ui::flushChatPersistence(st);
    }
    check("nothing_rewritten", std::all_of(ids.begin(), ids.end(),
                                           [&](const auto& id) { return read(id) == before[id]; }));

    open("cs2");
    check("opening_reads_the_messages", st.chat.size() == 2 && st.chat[1].text == "Done, part cs2." &&
                                            st.chat[1].activity.size() == 1);
    open("cs3");
    tick();
    check("unchanged_chat_goes_back_to_its_file", onDisk("cs2") && onDisk("cs1"));

    open("cs2");
    st.chat[1].activity[0].expanded = true;   // shown, but not part of the file
    open("cs3");
    tick();
    check("opened_row_is_kept", !onDisk("cs2") && find("cs2")->msgs[1].activity[0].expanded);
    if (auto* msgs = conversationMsgs(st, "cs4")) msgs->back().text += " Late.";
    tick();
    ui::flushChatPersistence(st);
    check("late_change_is_saved", !onDisk("cs4") && read("cs4").find("part cs4. Late.") != std::string::npos);

    ui::renameConversation(st, pchatConvIndex(st, "cs5"), "Renamed");
    ui::flushChatPersistence(st);
    const auto renamed = nlohmann::json::parse(read("cs5"), nullptr, false);
    check("rename_keeps_the_messages", renamed.value("title", std::string()) == "Renamed" &&
                                           renamed["msgs"] == nlohmann::json::parse(before["cs5"])["msgs"]);

    ui::loadChatHistory(st);
    { std::ofstream(path("cs2"), std::ios::trunc) << "{\"broken"; }
    const std::string active = st.activeConvId();
    open("cs2");
    ui::flushChatPersistence(st);
    check("unreadable_chat_is_refused_and_left_alone",
          st.activeConvId() == active && onDisk("cs2") && read("cs2") == "{\"broken");
    { std::ofstream(path("cs2"), std::ios::trunc) << before["cs2"]; }

    const int fork = ui::forkConversation(st, pchatConvIndex(st, "cs4"));
    check("fork_copies_the_messages", fork >= 0 && st.chat.size() == 2 &&
                                          st.chat[1].text == "Done, part cs4. Late.");
    ui::closeConversation(st, pchatConvIndex(st, "cs5"));
    ui::flushChatPersistence(st);
    check("delete_removes_the_file", !fs::exists(path("cs5")) && !find("cs5"));
    ui::loadChatHistory(st);
    check("the_rest_is_still_there", find("cs1") && find("cs2") && find("cs3") && find("cs4") &&
                                         !find("cs5") && read("cs1") == before["cs1"]);
    finish();
}

// Drive the real per-conversation event/result drain without a provider. The injected
// envelopes are the translated OMP manual_compaction_start/end and context_update frames.
static struct CompactUiShot {
    bool init = false, want = false, done = false, failed = false, baseline = false;
    int step = 0, settle = 0, owner = -1;
    double started = 0;
    std::string dir, capture, queued, ownerId;
    nlohmann::json checks = nlohmann::json::array();
} g_compactUi;

static void compactUiCheck(const char* name, bool ok, const nlohmann::json& evidence = {}) {
    auto& p = g_compactUi;
    p.checks.push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("compact_ui: %s %s %s\n", ok ? "PASS" : "FAIL", name, evidence.dump().c_str());
    std::fflush(stdout);
    if (!ok) p.failed = true;
}

void compactUiTick(AppState& st) {
    auto& p = g_compactUi;
    if (!p.init) {
        p.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        p.want = st.shot && mode && std::strcmp(mode, "compact_ui") == 0;
        if (!p.want) return;
        const char* dir = std::getenv("CHUDWARE_COMPACT_UI_OUT");
        p.dir = dir ? dir : "scratch/compact_ui_shots";
        p.baseline = std::getenv("CHUDWARE_COMPACT_UI_BASELINE") != nullptr;
        std::filesystem::create_directories(p.dir);
        p.started = pipingNow();
    }
    if (!p.want || p.done) return;
    if (pipingNow() - p.started > 120) {
        compactUiCheck("timeout", false, {{"step", p.step}});
        p.done = true;
        p.capture = p.dir + "/timeout.png";
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !p.capture.empty()) return;
    ui::audit::observedItems();
    st.showAIPanel = true;
    st.activeWorkspace = AppState::Workspace::Model;
    if (p.settle > 0) { --p.settle; return; }
    if (!p.queued.empty()) { p.capture = p.queued; p.queued.clear(); return; }
    auto next = [&](int step, const char* image = nullptr) {
        p.step = step;
        p.settle = 8;
        if (image) p.queued = p.dir + "/" + image + ".png";
    };
    auto event = [&](JobState& job, const char* kind, nlohmann::json data,
                     const std::string& notes = std::string()) {
        std::lock_guard<std::mutex> lk(job.evMtx);
        job.events.push_back({std::string("orch_") + kind, notes,
                              std::make_shared<const nlohmann::json>(std::move(data))});
    };
    auto start = [&]() -> JobState& {
        ui::composerSetText(st, "");
        ChatMsg m;
        m.running = true;
        m.compactionRun = true;
        m.liveStatus = "Compacting context\xe2\x80\xa6";
        st.chat.push_back(std::move(m));
        auto run = st.activeRun();
        run->isCompaction = true;
        run->compactionTurn = nlohmann::json::object();
        run->compactionCommand = "/compact summary keep the dimensions";
        run->convId = st.activeConvId();
        run->docKey = st.chatDocKey;
        run->runId = "compact-ui";
        run->error.clear();
        run->errorDetail.clear();
        run->stopReason.clear();
        run->stopRequested = false;
        run->ready = false;
        run->running = true;
        st.agentV2Running = true;
        st.status = "Compacting context...";
        st.livePhase = "Compacting context\xe2\x80\xa6";
        return *run;
    };
    auto startEvent = [&](JobState& job) {
        event(job, "sub_run", {{"id", "compaction:compact-ui"}, {"purpose", "Compacting context"},
                               {"status", "running"}});
    };
    auto finish = [&](JobState& job, const std::string& outcome, bool stream) {
        nlohmann::json comp = {{"method", "soft"}, {"tokensBefore", 150000}, {"tokensAfter", 22000},
                               {"tokensBeforeEstimated", false}, {"tokensAfterEstimated", true}};
        if (stream) {
            const std::string title = outcome == "committed"
                ? "Context compacted (150.0k to ~22.0k tokens)"
                : outcome == "cancelled" ? "Context compaction cancelled"
                : outcome == "skipped" ? "Context compaction skipped" : "Context compaction failed";
            if (outcome == "committed")
                event(job, "agent.context", {{"used", 22000}, {"source", "estimate"}});
            event(job, "sub_run", {{"id", "compaction:compact-ui"}, {"purpose", title},
                                   {"status", outcome == "committed" ? "done"
                                                  : outcome == "failed" ? "fail" : outcome}});
            event(job, "run_finished", {{"status", outcome == "committed" ? "done" : outcome}});
        }
        job.compactionTurn = {{"outcome", outcome}};
        if (outcome == "committed") job.compactionTurn["compaction"] = std::move(comp);
        if (outcome == "failed") job.errorDetail = stream ? "Provider request failed" : "worker_lane_busy";
        job.running = false;
        job.ready = true;
    };
    auto snapshot = [&](const ChatMsg& m) {
        nlohmann::json rows = nlohmann::json::array();
        for (const auto& a : m.activity)
            rows.push_back({{"title", a.title}, {"status", a.status}, {"stage", a.stage}});
        return nlohmann::json{{"running", m.running}, {"compaction", m.compactionRun},
                              {"text", m.text}, {"rows", rows}, {"status", st.status},
                              {"phase", st.livePhase}, {"tokens", st.lastContextTokens},
                              {"draft", ui::composerText(st)}};
    };
    switch (p.step) {
    case 0: {
        glfwSetWindowSize(st.win, 1280, 1000);
        ui::ensureConversations(st);
        st.chat.clear();
        ChatMsg user; user.fromUser = true; user.text = "Keep the mounting holes and dimensions.";
        st.chat.push_back(std::move(user));
        ChatMsg answer; answer.text = "The mounting holes are preserved.";
        // A Claude run in a 200k window (the hosted demo's cap): the meter marks automatic
        // compaction at 90% of it, 180k.
        answer.model = "claude-sonnet-5-5";
        st.chat.push_back(std::move(answer));
        st.designStarted = true;
        st.settings.contextWindow = 200000;
        st.lastContextTokens = 150000;
        st.lastContextWindow = 1000000;
        st.lastContextWindowSource = "probe";
        p.owner = st.activeConv;
        p.ownerId = st.activeConvId();
        JobState& job = start();
        startEvent(job);
        next(1, "01_running");
        break;
    }
    case 1: {
        auto& m = st.chat.back();
        compactUiCheck("running_row_is_live", m.running && m.activity.size() == 1 &&
                       m.activity[0].status == "running", snapshot(m));
        ui::submitTurn(st, "Please continue after compaction.");
        compactUiCheck("followup_is_queued_not_steered",
                       st.queuedPrompts.size() == 1 &&
                       st.queuedPrompts[0] == "Please continue after compaction.",
                       {{"queued", st.queuedPrompts}});
        // /compact is accepted during an ordinary run: it waits ahead of the queued message and
        // leaves the unsent attachment in the composer.
        auto& job = *st.activeRun();
        job.isCompaction = false;
        st.pendingAttachments = {"/tmp/unsent.png"};
        ui::submitTurn(st, "/compact keep the holes");
        compactUiCheck("compact_queues_first_during_a_run",
                       st.queuedPrompts == std::vector<std::string>{
                           "/compact keep the holes", "Please continue after compaction."} &&
                       st.queuedPromptDrafts.size() == 2 && st.queuedPromptDrafts[0].empty() &&
                       st.pendingAttachments.size() == 1 && job.running.load(),
                       {{"queued", st.queuedPrompts}, {"drafts", st.queuedPromptDrafts}});
        job.isCompaction = true;
        st.pendingAttachments.clear();
        ui::composerSetText(st, "/comp");   // 01a shows the menu row during a run
        event(job, "agent.context", {{"used", 22000}, {"source", "estimate"}});
        event(job, "sub_run", {{"id", "compaction:compact-ui"},
                               {"purpose", "Context compacted (150.0k to ~22.0k tokens)"},
                               {"status", "done"}});
        event(job, "run_finished", {{"status", "done"}});
        next(101, "01a_waiting_for_receipt");
        break;
    }
    case 101: {
        st.queuedPrompts.clear();
        st.queuedPromptDrafts.clear();
        ui::composerSetText(st, "");
        auto& m = st.chat.back();
        compactUiCheck("terminal_stream_waits_for_receipt",
                       m.running && m.text.empty() && !m.activity.empty() &&
                       m.activity[0].status == "done", snapshot(m));
        finish(*st.activeRun(), "committed", false);
        next(2, "02_committed");
        break;
    }
    case 2: {
        auto& m = st.chat.back();
        compactUiCheck("commit_has_one_notice_and_exact_meter",
                       !m.running && m.compactionRun && m.activity.size() == 1 &&
                       m.activity[0].status == "done" && m.text.find("Context compacted") == 0 &&
                       st.lastContextTokens == -22002 && st.livePhase.empty(), snapshot(m));
        int visibleNotices = 0;
        bool noticeFits = false;
        for (const auto& item : ui::audit::observedItems()) {
            if (item.value("label", std::string()) != m.text || !item.value("visible", false))
                continue;
            ++visibleNotices;
            const auto& r = item["full_rect"];
            const auto& clip = item["clip"];
            noticeFits = r[2].get<float>() <= clip[2].get<float>() + 1.0f &&
                         r[3].get<float>() <= clip[3].get<float>() + 1.0f;
        }
        compactUiCheck("one_wrapped_maintenance_notice", visibleNotices == 1 && noticeFits &&
                       m.text.find(" to ") != std::string::npos &&
                       m.text.find("\xe2\x86\x92") == std::string::npos,
                       {{"visible", visibleNotices}, {"fits", noticeFits}, {"text", m.text}});
        ui::persistChatHistory(st);
        ui::loadChatHistory(st);
        next(3, "03_reloaded");
        break;
    }
    case 3: {
        auto& m = st.chat.back();
        compactUiCheck("reload_keeps_maintenance_identity", m.compactionRun &&
                       !m.running && m.text.find("Context compacted") == 0 &&
                       st.lastContextTokens == -22002, snapshot(m));
        JobState& job = start();
        finish(job, "failed", false);
        next(4, "04_busy_refusal");
        break;
    }
    case 4: {
        auto& m = st.chat.back();
        compactUiCheck("busy_failure_restores_command", !m.running &&
                       m.text.find("Couldn't compact") == 0 &&
                       m.text.find("worker_lane_busy") == std::string::npos &&
                       ui::composerText(st) == "/compact summary keep the dimensions" &&
                       st.livePhase.empty(), snapshot(m));
        JobState& job = start();
        startEvent(job);
        next(5);
        break;
    }
    case 5:
        finish(*st.activeRun(), "failed", true);
        next(6, "05_provider_failure");
        break;
    case 6: {
        auto& m = st.chat.back();
        compactUiCheck("provider_failure_settles", !m.running && !m.activity.empty() &&
                       m.activity[0].status == "fail" && m.text.find("Provider request failed") != std::string::npos,
                       snapshot(m));
        JobState& job = start();
        startEvent(job);
        next(7);
        break;
    }
    case 7:
        // No IPC is sent: this shot's synthetic job is not a worker-owned run.
        st.workerStarted = false;
        ui::requestStopRun(st);
        st.workerStarted = true;
        next(8, "06_stopping");
        break;
    case 8:
        compactUiCheck("stop_waits_for_real_receipt", st.chat.back().running &&
                       st.activeRun()->stopRequested.load() &&
                       st.chat.back().liveStatus == "Stopping compaction\xe2\x80\xa6",
                       snapshot(st.chat.back()));
        finish(*st.activeRun(), "cancelled", true);
        next(9, "07_stopped");
        break;
    case 9: {
        auto& m = st.chat.back();
        compactUiCheck("stop_settles_without_spinning", !m.running && !m.activity.empty() &&
                       m.activity[0].status != "running" && m.text == "Compaction stopped." &&
                       st.livePhase.empty(), snapshot(m));
        JobState& job = start();
        startEvent(job);
        next(10);
        break;
    }
    case 10:
        finish(*st.activeRun(), "skipped", true);
        next(11, "08_skipped");
        break;
    case 11: {
        auto& m = st.chat.back();
        compactUiCheck("skipped_settles_truthfully", !m.running && !m.activity.empty() &&
                       m.activity[0].status == "skipped" && m.text.find("skipped") != std::string::npos,
                       snapshot(m));
        JobState& job = start();
        startEvent(job);
        ui::newConversation(st);
        ChatMsg u; u.fromUser = true; u.text = "This is another conversation.";
        st.chat.push_back(std::move(u));
        compactUiCheck("switch_clears_foreign_compaction_status",
                       st.livePhase.empty() && st.status != "Compacting context...",
                       {{"status", st.status}, {"phase", st.livePhase}});
        compactUiCheck("fresh_conversation_does_not_inherit_context_window",
                       st.lastContextWindow == 0 && st.lastContextWindowSource.empty(),
                       {{"window", st.lastContextWindow}, {"source", st.lastContextWindowSource}});
        st.lastContextWindow = 200000;
        st.lastContextWindowSource = "catalog";
        if (std::getenv("CHUDWARE_COMPACT_UI_FAKE_WORKER")) {
            ui::submitTurn(st, "/compact snapcompact");
            auto* own = st.runIfExists(st.activeConvId());
            const bool launched = own && own->running.load() && own->isCompaction &&
                                  st.chat.back().compactionRun;
            compactUiCheck("compact_admitted_while_other_conversation_runs", launched,
                           {{"launched", launched}, {"other_running", st.convRunning(p.ownerId)}});
            if (launched) ui::requestStopRun(st);
            ui::submitTurn(st, "/compact summary");   // waits for the stopped run to settle
            compactUiCheck("compact_waits_for_the_settling_run", st.queuedPrompts.size() == 1,
                           {{"queued", st.queuedPrompts}});
            next(109, "09a_admission");
            break;
        }
        st.status = "Other conversation is working.";
        st.statusKind = 2;
        st.livePhase = "Other work";
        next(12, "09_background");
        break;
    }
    case 109: {
        if (!st.queuedPrompts.empty()) return;
        const auto compactions = std::count_if(st.chat.begin(), st.chat.end(),
                                               [](const ChatMsg& m) { return m.compactionRun; });
        const auto* own = st.runIfExists(st.activeConvId());
        compactUiCheck("queued_compact_launches_when_the_run_settles",
                       compactions == 2 && own && own->isCompaction,
                       {{"compactions", compactions}});
        if (own && own->running.load()) ui::requestStopRun(st);
        next(110);
        break;
    }
    case 110: {
        const auto* own = st.runIfExists(st.activeConvId());
        if (own && (own->running.load() || own->ready.load())) return;
        st.status = "Other conversation is working.";
        st.statusKind = 2;
        st.livePhase = "Other work";
        next(12, "09_background");
        break;
    }
    case 12: {
        auto* job = st.runIfExists(p.ownerId);
        st.agentV2Status = "Visible conversation status";
        event(*job, "provider_call", {{"provider", "fixture"}, {"model", "fixture"}},
              "Background provider work");
        next(120);
        break;
    }
    case 120: {
        compactUiCheck("background_event_preserves_visible_agent_status",
                       st.agentV2Status == "Visible conversation status",
                       {{"agent_status", st.agentV2Status}});
        auto* job = st.runIfExists(p.ownerId);
        finish(*job, "committed", true);
        next(13);
        break;
    }
    case 13: {
        compactUiCheck("background_completion_preserves_visible_status",
                       st.status == "Other conversation is working." && st.statusKind == 2 &&
                       st.livePhase == "Other work" && st.agentV2Status == "Visible conversation status",
                       {{"status", st.status}, {"status_kind", st.statusKind}, {"phase", st.livePhase},
                        {"agent_status", st.agentV2Status}});
        const bool selection = st.activeConvId() != p.ownerId;
        ui::switchConversation(st, p.owner);
        compactUiCheck("background_return_does_not_show_other_conversation_status",
                       st.status == "Context compacted." && st.statusKind == 0 &&
                       st.livePhase.empty() && st.agentV2Status.empty(),
                       {{"status", st.status}, {"status_kind", st.statusKind}, {"phase", st.livePhase},
                        {"agent_status", st.agentV2Status}});
        compactUiCheck("owner_context_window_restored_after_switch",
                       st.lastContextWindow == 1000000 && st.lastContextWindowSource == "probe",
                       {{"window", st.lastContextWindow}, {"source", st.lastContextWindowSource}});
        auto& m = st.chat.back();
        compactUiCheck("background_commit_owns_its_result", selection && st.activeConvId() == p.ownerId &&
                       m.compactionRun && !m.running && st.lastContextTokens == -22002,
                       snapshot(m));
        ChatMsg pending;
        pending.running = true;
        st.chat.push_back(std::move(pending));
        auto job = st.activeRun();
        job->isCompaction = false;
        job->convId = p.ownerId;
        job->runId = "background-normal";
        job->error.clear();
        job->errorDetail.clear();
        job->stopReason = "cancelled";
        job->ready = false;
        job->running = true;
        ui::newConversation(st);
        ChatMsg other;
        other.fromUser = true;
        other.text = "Another conversation on the same document.";
        st.chat.push_back(std::move(other));
        st.status = "Visible normal status";
        st.statusKind = 2;
        st.livePhase = "Visible normal phase";
        st.agentV2Status = "Visible normal agent status";
        job->docKey = st.chatDocKey;
        job->stopRequested = true;
        job->running = false;
        job->ready = true;
        next(130, "10_background_return");
        break;
    }
    case 130: {
        compactUiCheck("background_normal_completion_preserves_visible_status",
                       st.status == "Visible normal status" && st.statusKind == 2 &&
                       st.livePhase == "Visible normal phase" &&
                       st.agentV2Status == "Visible normal agent status",
                       {{"status", st.status}, {"status_kind", st.statusKind}, {"phase", st.livePhase},
                        {"agent_status", st.agentV2Status}, {"doc_key", st.chatDocKey}});
        ui::switchConversation(st, p.owner);
        compactUiCheck("background_normal_completion_updates_own_status",
                       st.status == "Stopped." && st.statusKind == 1 &&
                       st.livePhase.empty() && st.agentV2Status.empty(),
                       {{"status", st.status}, {"status_kind", st.statusKind}, {"phase", st.livePhase},
                        {"agent_status", st.agentV2Status}});
        next(14);
        break;
    }
    case 14: {
        JobState& job = start();
        startEvent(job);
        ui::newConversation(st);
        ChatMsg user; user.fromUser = true; user.text = "Keep this selection.";
        st.chat.push_back(std::move(user));
        ui::composerSetText(st, "A different draft");
        finish(job, "failed", false);
        next(15);
        break;
    }
    case 15: {
        compactUiCheck("background_failure_does_not_change_selection_or_draft",
                       st.activeConvId() != p.ownerId && ui::composerText(st) == "A different draft",
                       {{"active", st.activeConvId()}, {"draft", ui::composerText(st)}});
        ui::switchConversation(st, p.owner);
        compactUiCheck("background_failure_restores_own_command",
                       ui::composerText(st) == "/compact summary keep the dimensions",
                       snapshot(st.chat.back()));
        next(16, "12_background_failure");
        break;
    }
    case 16: {
        ui::composerSetText(st, "");
        ui::newConversation(st);
        ChatMsg a; a.fromUser = true; a.text = "Earlier request";
        st.chat.push_back(std::move(a));
        ChatMsg b; b.text = "Earlier response";
        st.chat.push_back(std::move(b));
        p.owner = st.activeConv;
        p.ownerId = st.activeConvId();
        next(18);
        break;
    }
    case 18: {
        JobState& job = start();
        startEvent(job);
        next(19);
        break;
    }
    case 19: {
        ui::persistChatHistory(st);
        st.activeRun()->running = false;
        // Simulate the fresh process's chrome as well as its detached job state.
        st.status = "Ready.";
        st.livePhase.clear();
        ui::loadChatHistory(st);
        compactUiCheck("interrupted_compaction_reload_is_unknown_not_answer",
                       st.chat.back().compactionRun && !st.chat.back().running &&
                       st.chat.back().text.find("result is unknown") != std::string::npos &&
                       st.lastContextTokens == -1, snapshot(st.chat.back()));
        next(20, "15_interrupted_reload");
        break;
    }
    case 20: {
        JobState& job = start();
        startEvent(job);
        finish(job, "committed", false);
        job.compactionTurn["compaction"]["tokensAfter"] = 0;
        job.compactionTurn["compaction"]["tokensAfterEstimated"] = false;
        next(21, "16_measured_zero");
        break;
    }
    case 21:
        compactUiCheck("committed_zero_is_not_reestimated",
                       st.lastContextTokens == std::numeric_limits<int>::min() && !st.chat.back().running,
                       snapshot(st.chat.back()));
        p.done = true;
        p.capture = p.dir + "/17_final.png";
        break;
    }
}

bool compactUiEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& p = g_compactUi;
    if (!p.want) return false;
    ++st.frame;
    if (!p.capture.empty()) {
        writeBackbufferPng(p.capture.c_str(), dw, dh, p.done ? screenshotPath : nullptr);
        std::printf("compact_ui: screenshot -> %s\n", p.capture.c_str());
        p.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (p.done) {
        std::ofstream out(p.dir + "/report.json");
        out << nlohmann::json({{"ok", !p.failed}, {"checks", p.checks}}).dump(2) << '\n';
        out.close();
        if ((p.failed && !p.baseline) || !out) { std::fflush(nullptr); std::_Exit(EXIT_FAILURE); }
        breakLoop = true;
    }
    return true;
}

// CHUDWARE_SHOT=steerstatus: chat-transcript positioning of mid-run user input. Seeds one live
// turn with a steer in every state, then drives the real event/settle paths: agent.steer
// delivered moves its bubble, late queued/failed/carried responses never move it back, and
// the run's end fails what it never confirmed. Resolved asks recover exact text-only replies
// on a real persistence/reload; ambiguous, unrelated, cross-turn and image replies stay honest.
// Live and restored pre-marker question cards both draw where the agent asked; a question still
// open when the app closed asks again with the user's draft.
// Captures + steerstatus_report.json land in
// scratch/steerstatus_shots; a failure exits non-zero. Run with a private HOME/XDG_DATA_HOME
// (gate.sh shot_env) — the seeded chat is persisted like any other.
struct SteerStatusShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0.0;
    std::string dir, capture, queued;
    nlohmann::json report;
};
static SteerStatusShot g_steer;

static bool steerCheck(const std::string& name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_steer;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("steerstatus: %s %s\n", ok ? "PASS" : "FAIL", name.c_str());
    std::fflush(stdout);
    if (!ok) {
        P.report["failure"] = name;
        P.failed = P.done = true;
        P.queued.clear();
        P.capture = P.dir + "/steerstatus_FAILED.png";
    }
    return ok;
}

static int steerStateOf(const AppState& st, const char* id) {
    for (const auto& m : st.chat)
        if (m.fromUser && m.steerId == id) return m.steerState;
    return -1;
}

void steerStatusTick(AppState& st) {
    auto& P = g_steer;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "steerstatus") == 0;
        if (!P.want) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::error_code ec;
        P.dir = std::filesystem::absolute(std::string(repo ? repo : ".") + "/scratch/steerstatus_shots", ec)
                    .lexically_normal().string();
        std::filesystem::remove_all(P.dir, ec);
        std::filesystem::create_directories(P.dir, ec);
        P.started = pipingNow();
        P.report = {{"scenario", "steerstatus"}, {"ok", false}, {"checks", nlohmann::json::array()},
                    {"captures", nlohmann::json::array()}};
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120) { steerCheck("timeout", false, {{"step", P.step}}); return; }
    if (st.frame < 5 || !P.capture.empty()) return;
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) { P.capture = P.queued; P.queued.clear(); return; }

    auto user = [&](const char* text, const char* id, int state) {
        ChatMsg m;
        m.fromUser = true;
        m.text = text;
        m.steerId = id ? id : "";
        m.steerState = state;
        st.chat.push_back(std::move(m));
    };
    switch (P.step) {
    case 0: {
        st.chat.clear();
        user("Redesign the turret base for one MG996R.", nullptr, STEER_NONE);
        ChatMsg split;
        split.text = "Single shoulder servo; checking the carrier with an FEA ladder.";
        split.steerSplit = true;
        st.chat.push_back(std::move(split));
        user("Don't worry about FEA, just eyeball it.", "s-queued", STEER_QUEUED);
        user("Remove the dead space and add a roof.", "s-sent", STEER_SENDING);
        user("Make it out of PETG.", "s-carried", STEER_CARRIED);
        user("Mount the motor above it too.", "s-failed", STEER_FAILED);
        ChatMsg live;
        live.running = true;
        live.liveStatus = "Running write";
        st.chat.push_back(std::move(live));
        // The real delivery event, then the control-lane "queued" reply arriving late.
        const bool handled = ::feedSteerEvent(
            st.chat, "agent.steer", {{"steer_id", "s-sent"}, {"status", "delivered"}});
        const bool regressed = ::setSteerState(st.chat, "s-sent", STEER_QUEUED);
        if (!steerCheck("delivered_event_moves_its_bubble",
                        handled && !regressed && steerStateOf(st, "s-sent") == STEER_DELIVERED,
                        {{"state", steerStateOf(st, "s-sent")}, {"regressed", regressed}}))
            return;
        const bool lateFailed = ::setSteerState(st.chat, "s-sent", STEER_FAILED);
        const bool lateCarried = ::setSteerState(st.chat, "s-sent", STEER_CARRIED);
        if (!steerCheck("delivery_survives_late_failed_and_carried_control",
                        !lateFailed && !lateCarried &&
                            steerStateOf(st, "s-sent") == STEER_DELIVERED,
                        {{"state", steerStateOf(st, "s-sent")}}))
            return;
        ::feedSteerEvent(st.chat, "agent.steer",
                         {{"steer_id", "s-failed"}, {"status", "delivered"}});
        if (!steerCheck("late_delivery_recovers_previously_failed_bubble",
                        steerStateOf(st, "s-failed") == STEER_DELIVERED,
                        {{"state", steerStateOf(st, "s-failed")}}))
            return;
        if (!steerCheck("other_kinds_are_not_steer_events",
                        !::feedSteerEvent(st.chat, "agent.answer", nlohmann::json::object()),
                        nlohmann::json::object()))
            return;
        P.queued = P.dir + "/steerstatus_01_states.png";
        P.settle = 8;
        P.step = 1;
        return;
    }
    case 1: {
        st.chat.back().running = false;
        const bool changed = ::settleOpenSteers(st.chat);
        if (!steerCheck("run_end_fails_unconfirmed_steers",
                        changed && steerStateOf(st, "s-queued") == STEER_FAILED &&
                            steerStateOf(st, "s-sent") == STEER_DELIVERED &&
                            steerStateOf(st, "s-carried") == STEER_CARRIED,
                        {{"queued", steerStateOf(st, "s-queued")},
                         {"sent", steerStateOf(st, "s-sent")},
                         {"carried", steerStateOf(st, "s-carried")}}))
            return;
        P.queued = P.dir + "/steerstatus_02_settled.png";
        P.settle = 8;
        P.step = 2;
        return;
    }
    case 2: {
        // Question cards sit where the agent asked, not after the rest of the turn.
        st.chat.clear();
        auto tool = [](const char* name, const char* target) {
            ActivityItem a;
            a.rowKind = 3;
            a.title = name;
            a.reason = target;
            a.status = "done";
            return a;
        };
        auto batch = [](const char* id, const char* status) {
            return askBatchFromJson({
                {"batch_id", id}, {"status", status},
                {"prompt", "Shorten the upper-arm frame and lower the motor onto a new roof?"},
                {"questions", {{{"id", "layout"}, {"kind", "choice"},
                                {"prompt", "Shorten the upper-arm frame and lower the motor onto a new roof?"},
                                {"options", {"Compact the frame", "Keep 80 mm spacing"}}}}},
                {"answers", {{"layout", "Compact the frame"}}}});
        };
        user("Remove the dead space and add a roof.", nullptr, STEER_NONE);
        // A turn saved before markers existed: anchored on load after its ask_user row.
        ChatMsg saved;
        saved.activity = {tool("inspect_assembly", "6-axis"), tool("ask_user", "upper arm"),
                          tool("add_features", "upper_arm"), tool("add_features", "upper_arm"),
                          tool("verify_battery", "upper_arm"), tool("save_part", "upper_arm")};
        saved.asks.push_back(batch("b_saved", "answered"));
        saved.text = "Compacted the frame and added the roof.";
        anchorLegacyAsks(saved);
        const bool savedAnchored = saved.activity.size() == 7 && saved.activity[2].rowKind == 20 &&
                                   saved.activity[2].stage == ui::askMarkerStage("b_saved");
        st.chat.push_back(std::move(saved));
        // A live turn: the question event marks its position; later tool rows follow it.
        user("Also round the roof edges.", nullptr, STEER_NONE);
        ChatMsg live;
        live.running = true;
        live.activity = {tool("describe_part", "upper_arm")};
        st.chat.push_back(std::move(live));
        ChatMsg* active = &st.chat.back();
        ::feedAskEvent(st.chat, active, "agent.question",
                       {{"batch_id", "b_live"},
                        {"questions", {{{"id", "r"}, {"kind", "text"},
                                        {"prompt", "Fillet radius for the roof edges?"}}}}});
        active->activity.push_back(tool("add_features", "roof fillets"));
        const bool liveAnchored = active->activity.size() == 3 && active->activity[1].rowKind == 20 &&
                                  active->activity[1].stage == ui::askMarkerStage("b_live");
        if (!steerCheck("question_cards_sit_where_asked", savedAnchored && liveAnchored,
                        {{"saved", savedAnchored}, {"live", liveAnchored}}))
            return;
        P.settle = 8;
        P.step = 3;
        return;
    }
    case 3:
        P.queued = P.dir + "/steerstatus_03_questions.png";
        P.settle = 8;
        P.step = 4;
        return;
    case 4: {
        ui::ensureConversations(st);
        st.chat.clear();
        user("Design the camera mount.", nullptr, STEER_NONE);
        ChatMsg asked;
        asked.text = "Checking the mount; this thought must survive recovery.";
        asked.steerSplit = true;
        auto resolved = [](const char* id, const char* reply) {
            return askBatchFromJson({
                {"batch_id", id}, {"status", "reply"}, {"reply", reply},
                {"questions", {{{"id", "mount"}, {"kind", "text"},
                                {"prompt", "How will you mount it?"}}}}});
        };
        asked.asks.push_back(resolved("b-recover", "Use command strips outdoors."));
        asked.asks.push_back(resolved("b-images", "Use the four holes [Image #1]."));
        asked.asks.push_back(resolved("b-ambiguous", "PETG"));
        // Open when the app closed: it must come back asking, with what the user had entered.
        AskBatch open = askBatchFromEvent(
            {{"batch_id", "b-open"}, {"run_id", "run-gone"},
             {"questions", {{{"id", "mount"}, {"kind", "choice"}, {"prompt", "Which mount?"},
                             {"options", {"Command strips", "Screws"}}, {"suggested", "Screws"}},
                            {{"id", "note"}, {"kind", "text"}, {"prompt", "Anything else?"}}}}});
        open.questions[0].choice = 0;
        askBufSet(open.questions[1].textBuf, "Keep it under 40 g");
        asked.asks.push_back(std::move(open));
        st.chat.push_back(std::move(asked));
        user("Use command strips outdoors.", "s-resolved", STEER_FAILED);
        user("Keep it stealthy.", "s-unconfirmed", STEER_QUEUED);
        user("Use the four holes [Image #1].", "s-image", STEER_FAILED);
        st.chat.back().imagePaths.push_back(P.dir + "/missing.png");
        user("PETG", "s-duplicate-a", STEER_FAILED);
        user("PETG", "s-duplicate-b", STEER_FAILED);
        user("A different turn.", nullptr, STEER_NONE);
        user("Use command strips outdoors.", "s-other-turn", STEER_FAILED);
        const size_t count = st.chat.size();
        ui::persistChatHistory(st);
        ui::loadChatHistory(st);
        if (!steerCheck("resolved_ask_recovers_saved_failed_text_reply",
                        steerStateOf(st, "s-resolved") == STEER_DELIVERED &&
                            st.chat.size() == count && st.chat[1].text ==
                                "Checking the mount; this thought must survive recovery.",
                        {{"state", steerStateOf(st, "s-resolved")}, {"messages", st.chat.size()}}))
            return;
        const AskBatch* reopened = nullptr;
        for (const AskBatch& b : st.chat[1].asks)
            if (b.batchId == "b-open") reopened = &b;
        if (!steerCheck("open_question_asks_again_with_draft_after_restart",
                        reopened && reopened->status == AskStatus::Pending &&
                            reopened->questions[0].choice == 0 &&
                            askBufStr(reopened->questions[1].textBuf) == "Keep it under 40 g",
                        {{"found", reopened != nullptr},
                         {"status", reopened ? askStatusName(reopened->status) : ""}}))
            return;
        if (!steerCheck("reload_keeps_unknown_images_ambiguous_and_other_turn_unread",
                        steerStateOf(st, "s-unconfirmed") == STEER_FAILED &&
                            steerStateOf(st, "s-image") == STEER_FAILED &&
                            steerStateOf(st, "s-duplicate-a") == STEER_FAILED &&
                            steerStateOf(st, "s-duplicate-b") == STEER_FAILED &&
                            steerStateOf(st, "s-other-turn") == STEER_FAILED,
                        {{"unknown", steerStateOf(st, "s-unconfirmed")},
                         {"image", steerStateOf(st, "s-image")},
                         {"ambiguous_a", steerStateOf(st, "s-duplicate-a")},
                         {"ambiguous_b", steerStateOf(st, "s-duplicate-b")},
                         {"other_turn", steerStateOf(st, "s-other-turn")}}))
            return;
        // Fold the actual question-answer feed path, then the corresponding mapped
        // delivery event, with a failed control result arriving on either side.
        ::setSteerState(st.chat, "s-unconfirmed", STEER_FAILED);
        ::feedAskEvent(st.chat, &st.chat[1], "agent.question",
                       {{"batch_id", "b-live-reply"},
                        {"questions", {{{"id", "finish"}, {"kind", "text"},
                                        {"prompt", "What finish?"}}}}});
        ::feedAskEvent(st.chat, nullptr, "agent.answer",
                       {{"batch_id", "b-live-reply"}, {"source", "reply"},
                        {"reply", "Keep it stealthy."}});
        ::feedSteerEvent(st.chat, "agent.steer",
                         {{"steer_id", "s-unconfirmed"}, {"status", "delivered"}});
        const bool regressed = ::setSteerState(st.chat, "s-unconfirmed", STEER_FAILED);
        if (!steerCheck("consumption_evidence_wins_in_both_response_orders",
                        !regressed && steerStateOf(st, "s-unconfirmed") == STEER_DELIVERED &&
                            st.chat[1].asks.back().status == AskStatus::Reply,
                        {{"state", steerStateOf(st, "s-unconfirmed")}}))
            return;
        P.queued = P.dir + "/steerstatus_04_recovered.png";
        P.settle = 8;
        P.step = 5;
        return;
    }
    case 5: {
        // A steer the agent has not read stays pinned under the live turn instead of sitting in
        // the transcript; a queued message waits below it, with its draft.
        st.chat.clear();
        st.queuedPrompts.clear();
        st.queuedPromptDrafts.clear();
        user("Redesign the turret base for one MG996R.", nullptr, STEER_NONE);
        ChatMsg live;
        live.running = true;
        live.text = "Checking the carrier before the next write.";
        live.liveStatus = "Running write";
        st.chat.push_back(std::move(live));
        user("Add a roof too.", "s-pin-a", STEER_SENDING);
        user("And make it PETG.", "s-pin-b", STEER_QUEUED);
        st.queuedPrompts.push_back("Then print it at 0.2 mm layers.");
        st.queuedPromptDrafts.push_back({{"attachments", nlohmann::json::array({"/tmp/pin_ref.png"})},
                                         {"inline_images", nlohmann::json::array()},
                                         {"context_refs", nlohmann::json::array()}});
        if (!steerCheck("pending_steers_trail_the_live_turn",
                        st.chat.size() == 4 && ::pendingSteerTail(st.chat) == 2 &&
                            ui::aiTurnActive(st),
                        {{"size", st.chat.size()}, {"tail", ::pendingSteerTail(st.chat)}}))
            return;
        P.queued = P.dir + "/steerstatus_05_pinned.png";
        P.settle = 8;
        P.step = 6;
        return;
    }
    case 6: {
        // The agent reads the first steer: it takes its place below the turn so far, a fresh
        // live turn opens under it and the steer still unread stays pinned. A repeated delivery
        // event places nothing.
        const bool handled = ::feedSteerEvent(
            st.chat, "agent.steer", {{"steer_id", "s-pin-a"}, {"status", "delivered"}});
        const bool placed = ui::placeSteerInTranscript(st, st.chat, "s-pin-a");
        const bool ordered = st.chat.size() == 5 && !st.chat[1].running && st.chat[1].steerSplit &&
                             st.chat[2].steerId == "s-pin-a" &&
                             st.chat[2].steerState == STEER_DELIVERED && !st.chat[3].fromUser &&
                             st.chat[3].running && st.chat[4].steerId == "s-pin-b" &&
                             ::pendingSteerTail(st.chat) == 4;
        if (!steerCheck("read_steer_places_at_delivery_point_and_opens_live_turn",
                        handled && placed && ordered,
                        {{"handled", handled}, {"placed", placed}, {"size", st.chat.size()}}))
            return;
        const bool again = ui::placeSteerInTranscript(st, st.chat, "s-pin-a");
        if (!steerCheck("repeated_delivery_places_nothing", !again && st.chat.size() == 5,
                        {{"again", again}, {"size", st.chat.size()}}))
            return;
        P.queued = P.dir + "/steerstatus_06_placed.png";
        P.settle = 8;
        P.step = 7;
        return;
    }
    case 7: {
        // Cancel on a queued message hands it back to the composer, merged with what is already
        // staged there: queued text first, a blank line, the existing text; attachments unioned.
        ui::composerSetText(st, "Keep the wall 3 mm.");
        st.pendingAttachments = {"/tmp/pin_other.png"};
        ui::cancelQueuedPromptToComposer(st, 0);
        const std::string composed = ui::composerText(st);
        const bool merged = st.queuedPrompts.empty() && st.queuedPromptDrafts.empty() &&
                            composed == "Then print it at 0.2 mm layers.\n\nKeep the wall 3 mm." &&
                            st.pendingAttachments.size() == 2 &&
                            st.pendingAttachments[0] == "/tmp/pin_ref.png" &&
                            st.pendingAttachments[1] == "/tmp/pin_other.png";
        ui::composerSetText(st, std::string());
        st.pendingAttachments.clear();
        if (!steerCheck("cancel_returns_queued_message_to_composer_merged", merged,
                        {{"composer", composed}, {"queued", st.queuedPrompts.size()}}))
            return;
        P.queued = P.dir + "/steerstatus_07_cancelled.png";
        P.settle = 8;
        P.step = 8;
        return;
    }
    case 8: {
        // Edit on the unread steer: a run that already read it keeps it pinned; one that drops
        // it unread hands it back as the first queued message, open in the in-place editor.
        const std::string conv = st.activeConvId();
        ui::applySteerWithdrawal(st, conv, "s-pin-b", /*withdrawn=*/false, /*edit=*/true, "");
        const bool kept = st.chat.size() == 5 && ::pendingSteerTail(st.chat) == 4 &&
                          st.queuedPrompts.empty();
        if (!steerCheck("withdraw_refused_keeps_the_pinned_steer", kept,
                        {{"conv", conv}, {"size", st.chat.size()},
                         {"queued", st.queuedPrompts.size()}}))
            return;
        ui::applySteerWithdrawal(st, conv, "s-pin-b", /*withdrawn=*/true, /*edit=*/true, "");
        const bool requeued = st.chat.size() == 4 && ::pendingSteerTail(st.chat) == 4 &&
                              st.queuedPrompts.size() == 1 &&
                              st.queuedPrompts[0] == "And make it PETG." &&
                              st.queuedPromptDrafts.size() == 1 &&
                              ui::queuedPromptEditHoldsDrain();
        if (!steerCheck("withdrawn_steer_reopens_as_first_queued_message_in_editor", requeued,
                        {{"size", st.chat.size()}, {"queued", st.queuedPrompts}}))
            return;
        P.settle = 8;
        P.step = 9;
        return;
    }
    case 9: {
        // Drawn frames later the editor is still open on it, so the drain never sends it.
        if (!steerCheck("editor_holds_the_withdrawn_steer",
                        ui::queuedPromptEditHoldsDrain() && st.queuedPrompts.size() == 1,
                        {{"queued", st.queuedPrompts.size()}}))
            return;
        P.report["ok"] = true;
        P.done = true;
        P.capture = P.dir + "/steerstatus_08_withdrawn_edit.png";
        return;
    }
    default:
        return;
    }
}

bool steerStatusEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_steer;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        std::printf("steerstatus: screenshot -> %s (%dx%d)\n", P.capture.c_str(), dw, dh);
        std::fflush(stdout);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (P.done && P.capture.empty()) {
        const std::string path = P.dir + "/steerstatus_report.json";
        std::ofstream out(path, std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        std::printf("steerstatus: report -> %s ok=%d\n", path.c_str(), (int)P.report.value("ok", false));
        std::fflush(stdout);
        if (P.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// CHUDWARE_SHOT=toolnest: one finished assistant turn in which a sub-agent made nearly every call —
// the shape of the live TBOT session that flooded the transcript with 4,491 flat tool rows. A Main
// read, the Harness sub-agent's card, its direct calls, one Harness Eval whose Python bridged 60 CAD
// calls (some failed; they land BEFORE the Eval's own row, as live), a small Main Eval with its own
// bridged calls, the Main `task` call and a closing Main call. Captures:
//   01 collapsed   — the card and Main's Eval summarize what hangs under them;
//   02 agent open  — the card's calls in arrival order, its Eval collapsed to a summary;
//   03 eval open   — that Eval's 50 latest bridged calls under "10 earlier calls · 1 failed";
//   04 retry       — owners closed, the run live again with a second sub-agent (Scout) asleep
//                    between provider retries: "waiting on provider retry" beside its totals;
//   05 wait        — Main waits on a background job: its row says which job, how long and what
//                    the job is doing, and its time ticks.
// Every sub-agent card's second line is its own requests / context / spend / model, from the
// progress frames (services/agent/omp_events.py::_subagent_usage).
// The images the agent was shown are part of the same captures: a render under the Main call that
// returned it, a call whose image the model was sent only the path of ("not shown to the model"),
// one whose file is gone and shows the copy kept with the conversation, "+3 more" for what the
// event left out, and, closed, the Harness card and Main's Eval showing the latest images of the
// calls nested under them (00 is the head of the turn, 01 its tail). 01b is the viewer a click on
// the first render opens.
// Captures + toolnest_report.json land in scratch/toolnest_shots; a failed check exits non-zero.
struct ToolNestShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, waited = 0;
    double started = 0.0;
    std::string dir, capture, queued, render;
    SceneShotInput input;
    nlohmann::json report;
};
static ToolNestShot g_toolNest;
static bool cscWriteRenderPng(const std::string& path, int w, int h, int variant);
static bool cscChatWheel(bool top);

static bool toolNestCheck(const std::string& name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_toolNest;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("toolnest: %s %s\n", ok ? "PASS" : "FAIL", name.c_str());
    std::fflush(stdout);
    if (!ok) {
        P.report["failure"] = name;
        P.failed = P.done = true;
        P.queued.clear();
        P.capture = P.dir + "/toolnest_FAILED.png";
    }
    return ok;
}

// The turn, folded through the real feed (feedTurnActivity) exactly as the OMP producer reports it:
// `parent` is the caller (the spawning task call, or the Eval that bridged the call), `agent` the
// sub-agent that made it.
static void toolNestSeed(AppState& st) {
    st.chat.clear();
    st.designStarted = true;
    const double now = chatNowEpoch();
    ChatMsg user;
    user.fromUser = true;
    user.ts = now - 900.0;
    user.text = "Replace the hand-modelled cylinder and sphere harness parts with a real wiring-harness "
                "study of the belly.";
    st.chat.push_back(std::move(user));
    ChatMsg turn;
    turn.ts = now - 880.0;
    st.chat.push_back(std::move(turn));
    ChatMsg& A = st.chat.back();
    int seq = 0;
    // The images the calls returned, as files: the producer sends paths, never pixels.
    const std::string imageDir = g_toolNest.dir + "/images";
    std::error_code imageEc;
    std::filesystem::create_directories(imageDir, imageEc);
    const auto png = [&](const std::string& name, int variant) {
        const std::string path = imageDir + "/" + name + ".png";
        cscWriteRenderPng(path, 320, 240, variant);
        return path;
    };
    const auto image = [](const std::string& path) {
        return nlohmann::json{{"path", path}, {"kind", "image"}};
    };
    const auto shot = [&](const std::string& name, int variant) {
        return nlohmann::json{{"artifacts", nlohmann::json::array({image(png(name, variant))})}};
    };
    const auto call = [&](const std::string& id, const char* tool, const std::string& target, bool ok,
                          const char* parent, const char* agent, const char* args = "{}",
                          const nlohmann::json& extra = nlohmann::json()) {
        nlohmann::json ev = {{"id", id}, {"tool_name", tool}, {"target", target},
                             {"args_preview", args}, {"latency_ms", 120 + 37 * (seq++ % 11)},
                             {"ok", ok}};
        if (extra.is_object()) ev.update(extra);
        if (!ok) {
            const std::string name = tool;
            ev["error_preview"] =
                name == "harness_route" ? "route_check_failed: final bundle s2 violates bend or clearance"
                : name == "verify_battery" || name == "harness_check"
                    ? "check_failed: 6 routes violate the minimum bend radius"
                    : "bad_args: unknown connector id";
        }
        if (*parent) ev["parent_id"] = parent;
        if (*agent) ev["subagent_id"] = agent;
        ::feedTurnActivity(A, "agent.tool_call", ev);
    };
    const std::string purpose = "Harness: replace the hand-modelled harness with a real wiring study";
    call("m-read", "read", "PLAN.md", true, "", "");
    // A render Main asked for itself: the picture under the row, its caption beside it.
    g_toolNest.render = png("belly_iso", 0);
    call("m-render", "render_part", "belly bracket", true, "", "", "{\"view\": \"iso\"}",
         {{"artifacts", nlohmann::json::array({image(g_toolNest.render)})},
          {"image_caption", "Isometric view of the belly bracket: four mounting holes, one pocket."}});
    // Two of five views listed: the first reached the model as a path only, the second's file is
    // gone and the row shows the copy kept with the conversation. Three more were not listed.
    nlohmann::json pathOnly = image(png("belly_front", 1));
    pathOnly["delivered"] = false;
    nlohmann::json pruned = image(imageDir + "/belly_section_pruned.png");
    pruned["thumb_path"] = png("belly_section_copy", 1);
    call("m-views", "render_views", "belly bracket", true, "", "", "{\"views\": 5}",
         {{"artifacts", nlohmann::json::array({pathOnly, pruned})}, {"artifacts_omitted", 3},
          {"image_caption", "Front and section views of the belly bracket."}});
    // The card's run totals, as the producer maps AgentProgress onto sub_run: lifecycle frames carry
    // none, each progress frame the latest of every value (retry_state only while the sub-agent
    // sleeps between provider retries).
    ::feedTurnActivity(A, "sub_run", {{"id", "Harness"}, {"purpose", purpose}, {"status", "running"}});
    const auto progress = [&](int requests, long long tokens, int context, double cost, int ms,
                              const nlohmann::json& retry) {
        nlohmann::json ev = {{"id", "Harness"}, {"purpose", purpose}, {"status", "running"},
                             {"requests", requests}, {"tokens", tokens}, {"context_tokens", context},
                             {"context_window", 1000000}, {"cost_usd", cost}, {"duration_ms", ms},
                             {"resolved_model", "anthropic/claude-sonnet-5-5:high"}};
        if (retry.is_object()) ev["retry_state"] = retry;
        ::feedTurnActivity(A, "sub_run", ev);
    };
    // The sub-agent's own calls (parent = the Main task call), then its Eval's bridged calls, then
    // the Eval's own row: it lands when the Eval finishes.
    const char* const kDirect[] = {"inspect_part", "harness_add_connector", "harness_add_wire",
                                   "harness_route", "harness_check"};
    for (int i = 0; i < 30; ++i)
        call("h-" + std::to_string(i), kDirect[i % 5], "belly harness " + std::to_string(i),
             i % 11 != 7, "task-1", "Harness", "{}",
             i == 3 ? shot("harness_direct", 0) : nlohmann::json());
    progress(96, 3100000, 212000, 3.94, 130000,
             {{"attempt", 2}, {"max_attempts", 5}, {"delay_ms", 8000}, {"error", "429 rate limited"}});
    const char* const kBridged[] = {"harness_add_connector", "harness_add_wire", "harness_route"};
    for (int i = 0; i < 60; ++i)
        call("hb-" + std::to_string(i), kBridged[i % 3], "wire w" + std::to_string(i / 3),
             i % 9 != 8, "h-eval", "Harness", "{}",
             i % 12 == 5 ? shot("harness_route_" + std::to_string(i), (i / 12) % 2)
                         : nlohmann::json());
    call("h-eval", "eval", "route every wire", true, "task-1", "Harness",
         "for w in wires:\n    tool.harness_add_connector(**w.a)\n    tool.harness_add_wire(**w)\n"
         "    tool.harness_route(wire=w.id)");
    for (int i = 30; i < 33; ++i)
        call("h-" + std::to_string(i), "harness_check", "belly harness", true, "task-1", "Harness");
    progress(160, 5240000, 346000, 6.58, 252000, nullptr);   // the retry resolved: no retry_state
    ::feedTurnActivity(A, "sub_run", {{"id", "Harness"}, {"purpose", purpose}, {"status", "done"}});
    // Main's own Eval, with a handful of bridged calls of its own. Its start status arrives first,
    // as live, so its row exists (running) before the calls it bridges.
    ::feedTurnActivity(A, "status", {{"phase", "tool"}, {"text", "Running eval"},
                                     {"tool_name", "eval"}, {"tool_call_id", "m-eval"}});
    for (int i = 0; i < 6; ++i)
        call("mb-" + std::to_string(i), i % 2 ? "measure_clearance" : "describe_part",
             "belly part " + std::to_string(i), true, "m-eval", "", "{}",
             i % 2 ? shot("clearance_" + std::to_string(i), i / 2 % 2) : nlohmann::json());
    call("m-eval", "eval", "survey the belly parts", true, "", "",
         "for p in parts:\n    tool.describe_part(part=p)");
    call("task-1", "task", "Harness", true, "", "");
    call("m-verify", "verify_battery", "belly harness", false, "", "");
    A.text = "The Harness sub-agent built the wiring study: connectors, wires and routes replace the "
             "hand-modelled cylinders. Six routes still fail the bend check; the verification battery "
             "flags them.";
    markChatHistoryDirty();
}

void toolNestTick(AppState& st) {
    auto& P = g_toolNest;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "toolnest") == 0;
        if (!P.want) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        std::error_code ec;
        P.dir = std::filesystem::absolute(std::string(repo ? repo : ".") + "/scratch/toolnest_shots", ec)
                    .lexically_normal().string();
        std::filesystem::remove_all(P.dir, ec);
        std::filesystem::create_directories(P.dir, ec);
        P.started = pipingNow();
        P.report = {{"scenario", "toolnest"}, {"ok", false}, {"checks", nlohmann::json::array()},
                    {"captures", nlohmann::json::array()}};
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120) { toolNestCheck("timeout", false, {{"step", P.step}}); return; }
    if (st.frame < 5 || !P.capture.empty()) return;
    st.activeWorkspace = AppState::Workspace::Model;
    st.showAIPanel = true;
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) { P.capture = P.queued; P.queued.clear(); return; }

    // Open or close an owner the way a click does: the row's own state, revisions and the
    // message's caches.
    const auto setOwnerOpen = [&](ChatMsg& m, int rowKind, const std::string& stage, bool open) {
        for (size_t i = 0; i < m.activity.size(); ++i) {
            ActivityItem& a = m.activity[i];
            if (a.rowKind != rowKind || a.stage != stage) continue;
            a.expanded = open;
            a.userToggled = true;
            ++a.revision;
            ++m.revision;
            m.uiActivityDirtyFrom = std::min(m.uiActivityDirtyFrom, i);
            m.uiCachedH = -1.0f;
            return true;
        }
        return false;
    };
    const auto card = [](ChatMsg& m, const char* stage) -> const ActivityItem* {
        for (const ActivityItem& a : m.activity)
            if (a.rowKind == 17 && a.stage == stage) return &a;
        return nullptr;
    };
    switch (P.step) {
    case 0: {
        glfwSetWindowSize(st.win, 1280, 1000);
        toolNestSeed(st);
        ChatMsg& A = st.chat.back();
        const auto count = [&](auto pred) {
            int n = 0;
            for (const ActivityItem& a : A.activity) n += pred(a) ? 1 : 0;
            return n;
        };
        const int harness = count([](const ActivityItem& a) { return a.subagentId == "Harness"; });
        const int bridged = count([](const ActivityItem& a) { return a.parentId == "h-eval"; });
        const int top = count([](const ActivityItem& a) {
            return a.rowKind == 3 && a.parentId.empty() && a.subagentId.empty(); });
        if (!toolNestCheck("feed_stamps_subagent_and_parent",
                           harness == 94 && bridged == 60 && top == 6,
                           {{"subagent_rows", harness}, {"bridged_rows", bridged}, {"top_level", top}}))
            return;
        const ActivityItem* harnessCard = card(A, "subrun:Harness");
        const auto use = harnessCard ? ui::copilot::subRunUsageFromDetail(harnessCard->detail)
                                     : ui::copilot::SubRunUsage{};
        if (!toolNestCheck("card_keeps_latest_usage_across_frames",
                           harnessCard && harnessCard->status == "done" && use.requests == 160 &&
                               use.contextTokens == 346000 && use.contextWindow == 1000000 &&
                               std::fabs(use.costUsd - 6.58) < 1e-9 && !use.retrying &&
                               use.model == "anthropic/claude-sonnet-5-5:high",
                           {{"requests", use.requests}, {"context_tokens", use.contextTokens},
                            {"cost_usd", use.costUsd}, {"retrying", use.retrying},
                            {"model", use.model}}))
            return;
        // An Eval whose final call never arrives did not succeed: the turn's end settles its
        // row as stopped, never done.
        ChatMsg orphan;
        orphan.running = true;
        ::feedTurnActivity(orphan, "status", {{"phase", "tool"}, {"text", "Running eval"},
                                              {"tool_name", "eval"}, {"tool_call_id", "orphan"}});
        ::feedTurnActivity(orphan, "run_finished", {{"status", "done"}});
        const std::string orphanStatus =
            orphan.activity.empty() ? std::string() : orphan.activity.front().status;
        if (!toolNestCheck("unfinished_eval_settles_stopped", orphanStatus == "stopped",
                           {{"status", orphanStatus}}))
            return;
        // What the feed keeps about a row's images survives the packed detail, and a row saved
        // before the image trailer existed still reads as plain images.
        const auto rowOf = [&](const char* stage) -> const ActivityItem* {
            for (const ActivityItem& a : A.activity)
                if (a.rowKind == 3 && a.stage == stage) return &a;
            return nullptr;
        };
        const ActivityItem* views = rowOf("tool:m-views");
        const ui::ToolRowDetail viewParts = views ? ui::splitToolRowDetail(views->detail)
                                                  : ui::ToolRowDetail{};
        const ui::ToolRowEvidence viewEvidence = ui::toolRowEvidence(viewParts);
        const ui::ToolRowEvidence legacy = ui::toolRowEvidence(ui::splitToolRowDetail(
            "{}\n\x1e" "CAP\x1e\nIso\n\x1e" "ART\x1e\nimage\tC:/renders/a.png\nfile\tC:/out/a.step"
            "\n\x1e" "META\x1e\n1700000000\t0"));
        if (!toolNestCheck("image_trailer_round_trips",
                           viewEvidence.images.size() == 2 && viewEvidence.omitted == 3 &&
                               viewEvidence.images[0].withheld && viewEvidence.images[0].thumb.empty() &&
                               !viewEvidence.images[1].withheld && !viewEvidence.images[1].thumb.empty() &&
                               viewParts.cap == "Front and section views of the belly bracket." &&
                               viewParts.args.find('\x1e') == std::string::npos &&
                               legacy.images.size() == 1 && legacy.omitted == 0 &&
                               !legacy.images[0].withheld && legacy.images[0].thumb.empty(),
                           {{"images", viewEvidence.images.size()}, {"omitted", viewEvidence.omitted},
                            {"legacy_images", legacy.images.size()}}))
            return;
        P.settle = 12;
        P.waited = 0;
        P.step = 10;
        return;
    }
    case 10: {
        // The head of the turn, nothing opened: the rows that returned images show them. Decoding
        // is asynchronous: wait for the pictures rather than a fixed number of frames.
        const bool top = cscChatWheel(true);
        const ui::TimelineEvidenceStats drawn = ui::timelineEvidenceStats();
        const bool ready = top && drawn.rowImages == 3 && drawn.withheldChips == 1 &&
                           drawn.moreLines >= 1;
        if (!ready && ++P.waited < 900) return;
        if (!toolNestCheck("row_images_show_without_opening_anything", ready,
                           {{"at_top", top}, {"row_images", drawn.rowImages},
                            {"withheld_chips", drawn.withheldChips}, {"more_lines", drawn.moreLines}}))
            return;
        P.queued = P.dir + "/toolnest_00_images.png";
        P.settle = 4;
        P.step = 11;
        return;
    }
    case 11: {
        // A click on the first render opens the viewer on that file.
        const ui::TimelineEvidenceStats drawn = ui::timelineEvidenceStats();
        if (!P.input.click(drawn.firstRowImage)) return;
        P.settle = 6;
        P.step = 12;
        return;
    }
    case 12: {
        const std::string open = ui::imageLightboxPath();
        if (!toolNestCheck("click_opens_the_viewer", !open.empty() && open == P.render,
                           {{"viewer", open}, {"render", P.render}}))
            return;
        P.queued = P.dir + "/toolnest_01b_viewer.png";
        P.settle = 6;
        P.step = 13;
        return;
    }
    case 13: {
        if (!P.input.key(ImGuiKey_Escape)) return;
        P.settle = 6;
        P.step = 14;
        return;
    }
    case 14: {
        if (!toolNestCheck("viewer_closes", ui::imageLightboxPath().empty(), {})) return;
        P.waited = 0;
        P.step = 15;
        return;
    }
    case 15: {
        // The tail, still closed: the Harness card and Main's Eval show the latest images of the
        // calls nested under them, and count the earlier ones.
        const bool tail = cscChatWheel(false);
        const ui::TimelineEvidenceStats drawn = ui::timelineEvidenceStats();
        const bool ready = tail && drawn.ownerImages == 7 && drawn.moreLines >= 1;
        if (!ready && ++P.waited < 900) return;
        if (!toolNestCheck("closed_owners_show_nested_images", ready,
                           {{"at_tail", tail}, {"owner_images", drawn.ownerImages},
                            {"more_lines", drawn.moreLines}}))
            return;
        P.queued = P.dir + "/toolnest_01_collapsed.png";
        P.settle = 12;
        P.step = 1;
        return;
    }
    case 1: {
        if (!toolNestCheck("agent_card_opens",
                           setOwnerOpen(st.chat.back(), 17, "subrun:Harness", true), {})) return;
        glfwSetWindowSize(st.win, 1340, 1900);
        P.queued = P.dir + "/toolnest_02_agent_open.png";
        P.settle = 14;
        P.step = 2;
        return;
    }
    case 2: {
        if (!toolNestCheck("eval_opens", setOwnerOpen(st.chat.back(), 3, "tool:h-eval", true), {})) return;
        glfwSetWindowSize(st.win, 1340, 3000);
        P.settle = 16;
        P.step = 3;
        return;
    }
    case 3:
        P.queued = P.dir + "/toolnest_03_eval_open.png";
        P.step = 4;
        return;
    case 4: {
        // The run goes live again: owners closed, a second sub-agent asleep between provider retries.
        ChatMsg& A = st.chat.back();
        if (!toolNestCheck("owners_close",
                           setOwnerOpen(A, 3, "tool:h-eval", false) &&
                               setOwnerOpen(A, 17, "subrun:Harness", false), {})) return;
        ::feedTurnActivity(A, "sub_run", {
            {"id", "Scout"}, {"purpose", "Scout: survey the belly cavity clearances"},
            {"status", "running"}, {"requests", 9}, {"tokens", 1200000},
            {"context_tokens", 466000}, {"context_window", 1000000}, {"cost_usd", 2.14},
            {"duration_ms", 61000}, {"resolved_model", "anthropic/claude-opus-4-1"},
            {"retry_state", {{"attempt", 2}, {"max_attempts", 5}, {"delay_ms", 8000},
                             {"error", "429 rate limited: retry after 8s"}}}});
        A.running = true;
        A.liveStatus = "Waiting for Scout";
        glfwSetWindowSize(st.win, 1280, 1100);
        P.settle = 14;
        P.step = 5;
        return;
    }
    case 5: {
        const ActivityItem* scout = card(st.chat.back(), "subrun:Scout");
        const auto use = scout ? ui::copilot::subRunUsageFromDetail(scout->detail)
                               : ui::copilot::SubRunUsage{};
        if (!toolNestCheck("retry_state_reaches_the_card",
                           scout && scout->status == "running" && use.retrying &&
                               use.retryAttempt == 2 && use.retryMax == 5 && use.requests == 9,
                           {{"retrying", use.retrying}, {"attempt", use.retryAttempt},
                            {"requests", use.requests}}))
            return;
        P.queued = P.dir + "/toolnest_04_retry.png";
        P.step = 6;
        return;
    }
    case 6: {
        // A wait on a long solve, as live: its start, a quick Eval beside it that ends first, then
        // the wait's own progress. The final row replaces the running one, progress included.
        ChatMsg& A = st.chat.back();
        ::feedTurnActivity(A, "sub_run", {{"id", "Scout"}, {"status", "done"}});
        ChatMsg settled;
        for (ChatMsg* m : {&settled, &A}) {
            m->running = true;
            ::feedTurnActivity(*m, "status", {{"phase", "tool"}, {"text", "Running wait_job"},
                                              {"tool_name", "wait_job"}, {"tool_call_id", "m-wait"}});
            ::feedTurnActivity(*m, "agent.tool_call",
                               {{"tool_name", "eval"}, {"id", "m-quick"}, {"ok", true},
                                {"target", "read both studies"}, {"latency_ms", 60000}});
            ::feedTurnActivity(*m, "status", {{"phase", "tool"}, {"text", "Running wait_job"}});
            ::feedTurnActivity(*m, "status", {
                {"phase", "tool"}, {"tool_name", "wait_job"}, {"tool_call_id", "m-wait"},
                {"text", "Strength study \xC2\xB7 9 min so far \xC2\xB7 meshing, 104,730 elements"},
                {"progress", "Strength study \xC2\xB7 9 min so far \xC2\xB7 meshing, 104,730 elements"}});
        }
        ::feedTurnActivity(settled, "agent.tool_call", {{"tool_name", "wait_job"}, {"id", "m-wait"},
                                                        {"ok", true}, {"latency_ms", 144000}});
        const auto waitOf = [](ChatMsg& m) -> ActivityItem* {
            for (ActivityItem& a : m.activity)
                if (a.rowKind == 3 && a.stage == "tool:m-wait") return &a;
            return nullptr;
        };
        ActivityItem* live = waitOf(A);
        const ActivityItem* over = waitOf(settled);
        if (!toolNestCheck("a_wait_shows_its_job_while_it_runs",
                           live && live->status == "running" &&
                               live->reason.find("meshing, 104,730 elements") != std::string::npos &&
                               A.liveStatus == "Running wait_job" && over &&
                               over->status == "done" && over->reason.empty(),
                           {{"live", live ? live->reason : ""}, {"label", A.liveStatus},
                            {"after", over ? over->status + "|" + over->reason : ""}}))
            return;
        live->startedTs -= 144.0;
        A.uiCachedH = -1.0f;
        P.settle = 14;
        P.step = 7;
        return;
    }
    case 7:
        P.report["ok"] = true;
        P.done = true;
        P.capture = P.dir + "/toolnest_05_wait.png";
        return;
    default:
        return;
    }
}

bool toolNestEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_toolNest;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        std::printf("toolnest: screenshot -> %s (%dx%d)\n", P.capture.c_str(), dw, dh);
        std::fflush(stdout);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (P.done && P.capture.empty()) {
        const std::string path = P.dir + "/toolnest_report.json";
        std::ofstream out(path, std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        std::printf("toolnest: report -> %s ok=%d\n", path.c_str(), (int)P.report.value("ok", false));
        std::fflush(stdout);
        if (P.failed || !out) {
            std::fflush(nullptr);
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// Real clipboard/keyboard proof, isolated by the caller's HOME/XDG paths.
static struct ChatInlineShot {
    struct Key { ImGuiKey key; bool ctrl = false, shift = false; };
    bool want = false, init = false, done = false, failed = false, keyDown = false;
    int step = 0, settle = 0, keyIndex = 0;
    double started = 0;
    std::vector<Key> keys;
    std::vector<std::string> paths;
    std::string capture, convId;
    nlohmann::json report = {{"checks", nlohmann::json::array()}};
} g_chatInline;

static bool chatInlineCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_chatInline;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("chat_inline: %s %s\n", ok ? "PASS" : "FAIL", name);
    std::fflush(stdout);
    if (!ok) {
        P.failed = P.done = true;
        P.capture = "scratch/chat_inline_shots/FAILED.png";
    }
    return ok;
}

void chatInlineTick(AppState& st) {
    auto& P = g_chatInline;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "chat_inline") == 0;
        P.started = pipingNow();
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120) {
        chatInlineCheck("timeout", false, {{"step", P.step}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty()) return;
    st.activeWorkspace = AppState::Workspace::AI;
    ui::audit::observedItems();  // enable the real-item hooks before the click proof
    if (P.settle > 0) { --P.settle; return; }
    ImGuiIO& io = ImGui::GetIO();
    if (P.keyIndex < (int)P.keys.size()) {
        const auto& key = P.keys[P.keyIndex];
        io.AddKeyEvent(ImGuiMod_Ctrl, !P.keyDown && key.ctrl);
        io.AddKeyEvent(ImGuiMod_Shift, !P.keyDown && key.shift);
        io.AddKeyEvent(key.key, !P.keyDown);
        P.keyDown = !P.keyDown;
        if (!P.keyDown) ++P.keyIndex;
        return;
    }
    auto keys = [&](std::vector<ChatInlineShot::Key> k) {
        P.keys = std::move(k); P.keyIndex = 0; P.keyDown = false; P.settle = 2;
    };
    auto next = [&](int step, int settle = 6) { P.step = step; P.settle = settle; };
    auto itemCentre = [](const char* label, const char* window, float& x, float& y) {
        const auto& items = ui::audit::observedItems();
        const auto item = std::find_if(items.begin(), items.end(), [&](const auto& i) {
            return i.value("label", "") == label && i.value("visible", false) &&
                   i.value("window", "").find(window) != std::string::npos;
        });
        if (item == items.end()) return false;
        const auto& rect = (*item)["rect"];
        x = (rect[0].template get<float>() + rect[2].template get<float>()) * 0.5f;
        y = (rect[1].template get<float>() + rect[3].template get<float>()) * 0.5f;
        return true;
    };
    auto restoreImages = [&](const std::string& text) {
        st.pendingInlineImagePaths = P.paths;
        st.pendingAttachments.clear();
        ui::composerSetText(st, text);
    };
    switch (P.step) {
    case 0: {
        std::filesystem::create_directories("scratch/chat_inline_shots");
        glfwSetWindowSize(st.win, 1340, 1400);
        st.chat.clear();
        st.designStarted = true;
        ui::composerSetText(st, "Before SELECT After");
        if (!chatInlineCheck("clipboard_portrait_ready",
                std::system("xclip -selection clipboard -t image/png -i scratch/chat_inline_shots/portrait.png") == 0,
                nlohmann::json::object())) return;
        next(1);
        break;
    }
    case 1: {
        std::vector<ChatInlineShot::Key> k = {{ImGuiKey_Home, true}};
        for (int i = 0; i < 7; ++i) k.push_back({ImGuiKey_RightArrow});
        for (int i = 0; i < 6; ++i) k.push_back({ImGuiKey_RightArrow, false, true});
        k.push_back({ImGuiKey_V, true});
        keys(std::move(k)); next(2, 0);
        break;
    }
    case 2: {
        const auto text = ui::composerText(st);
        if (!chatInlineCheck("paste_replaces_mid_text_selection",
                             text == "Before [Image #1] After",
                             {{"text", text}})) return;
        io.AddInputCharactersUTF8("TAIL");
        next(3);
        break;
    }
    case 3: {
        const auto text = ui::composerText(st);
        if (!chatInlineCheck("caret_follows_pasted_reference",
                             text == "Before [Image #1]TAIL After", {{"text", text}})) return;
        if (!chatInlineCheck("clipboard_landscape_ready",
                std::system("xclip -selection clipboard -t image/png -i scratch/chat_inline_shots/landscape.png") == 0,
                nlohmann::json::object())) return;
        keys({{ImGuiKey_End, true}, {ImGuiKey_V, true}});
        next(4, 0);
        break;
    }
    case 4: {
        io.AddInputCharactersUTF8(" End");
        next(5);
        break;
    }
    case 5: {
        const auto text = ui::composerText(st);
        if (!chatInlineCheck("two_references_stay_at_paste_positions",
                    text == "Before [Image #1]TAIL After[Image #2] End", {{"text", text}})) return;
        P.paths = st.pendingInlineImagePaths;
        P.capture = "scratch/chat_inline_shots/composer.png";
        P.convId = st.activeConvId();
        ui::savePromptDraft(st, true);
        ChatMsg m; m.fromUser = true; m.text = text; m.imagePaths = P.paths;
        st.chat.push_back(std::move(m));
        ui::persistChatHistory(st);
        next(50);
        break;
    }
    case 50: {
        ui::newConversation(st);
        next(6);
        break;
    }
    case 6: {
        int index = -1;
        for (int i = 0; i < (int)st.conversations.size(); ++i)
            if (st.conversations[i].id == P.convId) index = i;
        if (!chatInlineCheck("original_conversation_exists", index >= 0,
                             {{"id", P.convId}})) return;
        ui::switchConversation(st, index);
        next(7);
        break;
    }
    case 7: {
        if (!chatInlineCheck("draft_restores_exact_image_roster",
                st.pendingInlineImagePaths == P.paths &&
                ui::composerText(st) == "Before [Image #1]TAIL After[Image #2] End",
                {{"text", ui::composerText(st)}, {"paths", st.pendingInlineImagePaths}})) return;
        std::string request = ui::composerText(st), bubble;
        const auto attachments = ui::consumeComposerAttachments(st, request, &bubble);
        if (!chatInlineCheck("send_preserves_order_without_duplicate_listing",
                attachments.size() == 2 && attachments[0].value("path", "") == P.paths[0] &&
                attachments[1].value("path", "") == P.paths[1] &&
                request == bubble && bubble == "Before [Image #1]TAIL After[Image #2] End",
                {{"request", request}, {"attachments", attachments}})) return;
        restoreImages("[Image #2]");
        next(8);
        break;
    }
    case 8: {
        std::string request = ui::composerText(st), bubble;
        const auto attachments = ui::consumeComposerAttachments(st, request, &bubble);
        if (!chatInlineCheck("deleted_reference_omitted_image_only_send_compacts_number",
                attachments.size() == 1 && attachments[0].value("path", "") == P.paths[1] &&
                request == "[Image #1]" && bubble == request,
                {{"request", request}, {"attachments", attachments}})) return;
        restoreImages("No images");
        next(9);
        break;
    }
    case 9: {
        std::string request = ui::composerText(st);
        const auto attachments = ui::consumeComposerAttachments(st, request);
        if (!chatInlineCheck("deleting_all_references_sends_no_images", attachments.empty(),
                             {{"attachments", attachments}})) return;
        restoreImages("[Image #2] then [Image #1]");
        next(10);
        break;
    }
    case 10: {
        std::string request = ui::composerText(st);
        const auto attachments = ui::consumeComposerAttachments(st, request);
        if (!chatInlineCheck("reordered_references_reorder_model_images",
                attachments.size() == 2 && attachments[0].value("path", "") == P.paths[1] &&
                attachments[1].value("path", "") == P.paths[0] &&
                request == "[Image #1] then [Image #2]",
                {{"request", request}, {"attachments", attachments}})) return;
        next(11);
        break;
    }
    case 11: {
        ui::composerSetText(st, "");
        ui::persistChatHistory(st);
        ui::loadChatHistory(st);
        next(12);
        break;
    }
    case 12: {
        if (!chatInlineCheck("history_reopen_restores_inline_message",
                !st.chat.empty() && st.chat[0].imagePaths == P.paths &&
                st.chat[0].text == "Before [Image #1]TAIL After[Image #2] End",
                {{"messages", st.chat.size()}})) return;
        P.capture = "scratch/chat_inline_shots/transcript.png";
        next(120);
        break;
    }
    // "Copy all" on the sent message, then Ctrl+V: the pictures come along with the text.
    case 120: {
        float x, y;
        if (!itemCentre("##attach_thumb", "##umsg", x, y)) return;
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        next(121, 0);
        break;
    }
    case 121:
        io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        next(122);
        break;
    case 122: {
        float x, y;
        if (!itemCentre("Copy all", "", x, y)) return;
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        next(123, 0);
        break;
    }
    case 123:
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        next(124);
        break;
    case 124:
        st.pendingInlineImagePaths.clear();
        ui::composerSetText(st, "");
        next(125);
        break;
    case 125:
        keys({{ImGuiKey_V, true}});
        next(126, 0);
        break;
    case 126:
        next(127);  // the paste lands in the box a frame later
        break;
    case 127: {
        if (!chatInlineCheck("copy_all_pastes_back_with_its_images",
                ui::composerText(st) == "Before [Image #1]TAIL After[Image #2] End" &&
                st.pendingInlineImagePaths == P.paths,
                {{"text", ui::composerText(st)}, {"paths", st.pendingInlineImagePaths}})) return;
        P.capture = "scratch/chat_inline_shots/copied.png";
        next(128);
        break;
    }
    case 128:
        st.pendingInlineImagePaths.clear();
        ui::composerSetText(st, "");
        next(13);
        break;
    case 13: {
        float x, y;
        if (!itemCentre("##attach_thumb", "##umsg", x, y)) return;
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        next(14, 0);
        break;
    }
    case 14:
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        next(15);
        break;
    case 15: {
        const auto* viewer = ImGui::FindWindowByName("##copilot_image_lightbox");
        if (!chatInlineCheck("inline_image_click_opens_full_size_viewer",
                             viewer && viewer->WasActive, nlohmann::json::object())) return;
        P.capture = "scratch/chat_inline_shots/viewer.png";
        next(16, 0);
        break;
    }
    case 16:
        io.AddKeyEvent(ImGuiKey_Escape, true);
        next(160, 0);
        break;
    case 160:
        io.AddKeyEvent(ImGuiKey_Escape, false);
        next(17);
        break;
    case 17: {
        st.chat.clear();
        ChatMsg m;
        m.fromUser = true;
        m.text = "Legacy before\n[attached image: portrait.png]\nLegacy between\n"
                 "[attached image: landscape.png]\nLegacy after";
        m.imagePaths = P.paths;
        st.chat.push_back(std::move(m));
        next(18);
        break;
    }
    case 18:
        P.report["ok"] = true;
        P.capture = "scratch/chat_inline_shots/legacy.png";
        P.done = true;
        break;
    }
}

bool chatInlineEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_chatInline;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = P.done;
    if (P.done) {
        std::ofstream("scratch/chat_inline_shots/report.json") << P.report.dump(2) << '\n';
        if (P.failed) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

// CHUDWARE_SHOT=composer_spell: the prompt box's spell check and word completion on the real
// widget. A typo gets squiggled, a ghost completion appears after a word prefix and Tab takes
// it, and the right-click menu's first correction replaces the typo in place. Then Up/Down
// recall of sent slash commands and the draft kept by a refused /compact.
static struct ComposerSpellShot {
    bool want = false, init = false, done = false, failed = false;
    int step = 0, settle = 0, mousePhase = 0;
    ImVec2 point;                 // click target, fixed for the whole press/release gesture
    std::vector<ImGuiKey> keys;   // tapped one per press/release frame pair
    int keyIndex = 0;
    bool keyDown = false;
    double started = 0;
    std::string capture;
    nlohmann::json report = {{"checks", nlohmann::json::array()}};
} g_composerSpell;

static bool composerSpellCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_composerSpell;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("composer_spell: %s %s\n", ok ? "PASS" : "FAIL", name);
    std::fflush(stdout);
    if (!ok) {
        P.failed = P.done = true;
        P.capture = "scratch/composer_spell_shots/FAILED.png";
    }
    return ok;
}

void composerSpellTick(AppState& st) {
    auto& P = g_composerSpell;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "composer_spell") == 0;
        P.started = pipingNow();
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120) {
        composerSpellCheck("timeout", false, {{"step", P.step}});
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty()) return;
    st.activeWorkspace = AppState::Workspace::AI;
    ui::audit::observedItems();   // enable the real-item hooks for the prompt/menu rects
    if (P.settle > 0) { --P.settle; return; }
    ImGuiIO& io = ImGui::GetIO();
    if (P.keyIndex < (int)P.keys.size()) {
        io.AddKeyEvent(P.keys[P.keyIndex], !P.keyDown);
        P.keyDown = !P.keyDown;
        if (!P.keyDown) ++P.keyIndex;
        return;
    }
    auto next = [&](int step, int settle = 6) { P.step = step; P.settle = settle; };
    auto tap = [&](std::vector<ImGuiKey> k, int step) {
        P.keys = std::move(k); P.keyIndex = 0; P.keyDown = false; next(step, 2);
    };
    static const std::string kTypo = "Make the bracekt thicker";
    switch (P.step) {
    case 0:
        std::filesystem::create_directories("scratch/composer_spell_shots");
        glfwSetWindowSize(st.win, 1340, 1000);
        st.chat.clear();
        st.designStarted = true;
        ui::composerSetText(st, kTypo);   // also refocuses the box
        next(1);
        break;
    case 1:
        // A fresh widget state puts the caret at 0: Ctrl+End before typing the prefix.
        P.capture = "scratch/composer_spell_shots/01_squiggle.png";
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(ImGuiKey_End, true);
        next(10, 0);
        break;
    case 10:
        io.AddKeyEvent(ImGuiKey_End, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        next(11, 1);
        break;
    case 11:
        io.AddInputCharactersUTF8(" and chamf");
        next(2);
        break;
    case 2:
        if (!composerSpellCheck("ghost_completes_word_prefix", composerSpellGhost() == "er",
                                {{"ghost", composerSpellGhost()}, {"text", ui::composerText(st)}}))
            return;
        P.capture = "scratch/composer_spell_shots/02_ghost.png";
        next(3, 1);
        break;
    case 3:
        io.AddKeyEvent(ImGuiKey_Tab, true);
        next(4, 0);
        break;
    case 4:
        io.AddKeyEvent(ImGuiKey_Tab, false);
        next(5);
        break;
    case 5: {
        const std::string text = ui::composerText(st);
        if (!composerSpellCheck("tab_takes_completion_and_keeps_focus",
                                text == kTypo + " and chamfer" &&
                                    ImGui::GetActiveID() != 0 && composerSpellGhost().empty(),
                                {{"text", text}, {"ghost", composerSpellGhost()}}))
            return;
        next(6);
        break;
    }
    case 6: {
        // Right-click the middle of "bracekt" on the real prompt item.
        const nlohmann::json* prompt = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", "").find("##aiprompt") == 0 && item.value("visible", false)) {
                prompt = &item;
                break;
            }
        if (!prompt) return;
        const auto& r = (*prompt)["rect"];
        const float x = r[0].get<float>() + ImGui::GetStyle().FramePadding.x +
                        ImGui::CalcTextSize("Make the bra").x;
        const float y = r[1].get<float>() + ImGui::GetStyle().FramePadding.y +
                        ImGui::GetTextLineHeight() * 0.5f;
        io.AddMousePosEvent(x, y);
        if (P.mousePhase == 1) io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
        if (P.mousePhase == 2) io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
        if (++P.mousePhase < 5) return;
        P.mousePhase = 0;
        next(7);
        break;
    }
    case 7: {
        const auto* fix = shotItem("bracket");
        if (!composerSpellCheck("right_click_offers_correction",
                                fix && shotItem("Add to dictionary") && shotItem("Ignore"),
                                {{"popup_open", ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)}}))
            return;
        P.capture = "scratch/composer_spell_shots/03_menu.png";
        next(8, 1);
        break;
    }
    case 8: {
        // The menu closes on release, so the target is found once and kept for the gesture.
        if (P.mousePhase == 0) {
            const auto* fix = shotItem("bracket");
            if (!fix) return;
            P.point = shotPoint(*fix);
        }
        io.AddMousePosEvent(P.point.x, P.point.y);
        if (P.mousePhase == 1) io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        if (P.mousePhase == 2) io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        if (++P.mousePhase < 5) return;
        P.mousePhase = 0;
        next(9, 8);
        break;
    }
    case 9: {
        const std::string text = ui::composerText(st);
        if (!composerSpellCheck("correction_replaces_word_in_place",
                                text == "Make the bracket thicker and chamfer",
                                {{"text", text}}))
            return;
        P.capture = "scratch/composer_spell_shots/04_corrected.png";
        next(20);
        break;
    }
    case 20: {
        // A slash command leaves no user bubble, yet Up must recall it (a failed /compact
        // focus text is otherwise retyped by hand). Trailing space: Enter sends, no menu.
        ChatMsg earlier;
        earlier.fromUser = true;
        earlier.text = "Earlier message\nsecond line";
        st.chat.push_back(std::move(earlier));
        ui::composerSetText(st, "/help ");
        tap({ImGuiKey_Enter}, 21);
        break;
    }
    case 21:
        if (!composerSpellCheck("slash_command_sent", ui::composerText(st).empty(),
                                {{"text", ui::composerText(st)}})) return;
        tap({ImGuiKey_UpArrow}, 22);
        break;
    case 22:
        if (!composerSpellCheck("up_recalls_newest_slash_command",
                                ui::composerText(st) == "/help",
                                {{"text", ui::composerText(st)}})) return;
        // "/help" opens the slash menu; a recalled entry still walks the history.
        tap({ImGuiKey_UpArrow}, 23);
        break;
    case 23:
        if (!composerSpellCheck("up_walks_past_command_to_older_message",
                                ui::composerText(st) == "Earlier message\nsecond line",
                                {{"text", ui::composerText(st)}})) return;
        // The caret lands on the recalled message's last line, so Down walks forward at once.
        tap({ImGuiKey_DownArrow}, 230);
        break;
    case 230:
        if (!composerSpellCheck("down_walks_forward_from_multiline_message",
                                ui::composerText(st) == "/help",
                                {{"text", ui::composerText(st)}})) return;
        tap({ImGuiKey_DownArrow}, 24);
        break;
    case 24:
        if (!composerSpellCheck("down_returns_to_empty_box", ui::composerText(st).empty(),
                                {{"text", ui::composerText(st)}})) return;
        ui::composerSetText(st, "/compact snapcompact keep details");
        tap({ImGuiKey_Enter}, 25);
        break;
    case 25:
        if (!composerSpellCheck("invalid_compact_preserves_draft",
                                ui::composerText(st) == "/compact snapcompact keep details",
                                {{"text", ui::composerText(st)}})) return;
        P.report["ok"] = true;
        P.capture = "scratch/composer_spell_shots/05_refused_compact_kept.png";
        P.done = true;
        break;
    }
}

bool composerSpellEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_composerSpell;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = P.done;
    if (P.done) {
        std::ofstream("scratch/composer_spell_shots/report.json") << P.report.dump(2) << '\n';
        if (P.failed) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

// CHUDWARE_SHOT=composer_row: the row above the prompt. Speed and context readouts, the context
// popover, and plan mode through /plan: on, off by its chip, queued during a run, per conversation.
// And the task list docked above it, which must hold still while its running time counts.
static struct ComposerRowShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0, planConv = -1, timerTick = 0;
    float listTop = 0.0f, uiScale = 1.0f;
    double started = 0;
    std::string capture;
    ImVec2 mouse{-FLT_MAX, -FLT_MAX};
    SceneShotInput input;
    nlohmann::json report = {{"checks", nlohmann::json::array()}};
} g_composerRow;

static void composerRowCheck(const char* name, bool ok, const nlohmann::json& evidence = {}) {
    auto& P = g_composerRow;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("composer_row: %s %s %s\n", ok ? "PASS" : "FAIL", name, evidence.dump().c_str());
    std::fflush(stdout);
    if (!ok) P.failed = true;
}

void composerRowTick(AppState& st) {
    auto& P = g_composerRow;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "composer_row") == 0;
        P.started = pipingNow();
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120) {
        composerRowCheck("timeout", false, {{"step", P.step}});
        P.done = true;
        P.capture = "scratch/composer_row_shots/FAILED.png";
        return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty()) return;
    st.showAIPanel = true;
    st.activeWorkspace = AppState::Workspace::Model;
    ui::audit::observedItems();
    if (P.step != 5) ImGui::GetIO().AddMousePosEvent(P.mouse.x, P.mouse.y);
    if (P.settle > 0) { --P.settle; return; }
    const auto next = [&](int step, const char* image = nullptr) {
        P.step = step;
        P.settle = 8;
        if (image) P.capture = std::string("scratch/composer_row_shots/") + image + ".png";
    };
    const auto labels = [] {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : ui::audit::observedItems())
            if (item.value("visible", false)) out.push_back(item.value("label", std::string()));
        return out;
    };
    const auto shows = [&](const std::string& text) {
        for (const auto& l : labels())
            if (l.get<std::string>().find(text) != std::string::npos) return true;
        return false;
    };
    const auto planOn = [&] { return st.aiInteraction == (int)CopilotMode::Plan; };
    switch (P.step) {
    case 0: {
        std::filesystem::create_directories("scratch/composer_row_shots");
        glfwSetWindowSize(st.win, 1280, 1000);
        ui::ensureConversations(st);
        st.chat.clear();
        ChatMsg user;
        user.fromUser = true;
        user.text = "Raise the standoff to 30 mm.";
        st.chat.push_back(std::move(user));
        ChatMsg answer;
        answer.model = "claude-opus-5-6";
        // Two requests, the first replayed: 1200 tokens in 10.1 s and 300 in 2.5 s.
        const nlohmann::json first = {{"id", "usage:1"}, {"input", 2900}, {"output", 1200},
                                      {"cache_read", 188300}, {"ttft_ms", 1000},
                                      {"duration_ms", 10100}};
        ::feedTurnActivity(answer, "agent.usage", first);
        ::feedTurnActivity(answer, "agent.usage", first);
        ::feedTurnActivity(answer, "agent.usage",
                             {{"id", "usage:2"}, {"output", 300}, {"duration_ms", 2500}});
        answer.text = "The standoff is 30 mm tall now. The top chamfer is unchanged.";
        composerRowCheck("usage_adds_no_transcript_row", answer.activity.empty() &&
                         answer.usage.size() == 2, {{"samples", answer.usage.size()}});
        st.chat.push_back(std::move(answer));
        st.designStarted = true;
        st.settings.contextWindow = 0;
        st.lastContextTokens = 201000;
        st.lastContextWindow = 1000000;
        st.lastContextWindowSource = "probe";
        ui::composerSetText(st, "");
        next(1, "01_row");
        P.settle = 40;   // the compaction setting is read off this thread
        P.capture.clear();
        break;
    }
    case 1: {
        const auto* context = shotItem("201k/400k");   // the whole label: no "ctx" before it
        const bool ok = shotItem("119 tok/s") && context && !shows("##aimode") &&
                        !shows("##planmode");
        composerRowCheck("speed_and_context_without_labels", ok, ok ? nlohmann::json{} : labels());
        if (context) P.mouse = shotPoint(*context);
        next(2, "01_row");
        P.settle = 12;
        break;
    }
    case 2:
        composerRowCheck("popover_shows_use_and_compaction_point",
                         shows("201k tokens used") && shows("Auto-compaction at 400k"));
        P.mouse = ImVec2(-FLT_MAX, -FLT_MAX);
        next(3, "02_popover");
        break;
    case 3:
        ui::submitTurn(st, "/plan");
        next(4);
        break;
    case 4:
        composerRowCheck("plan_command_turns_plan_mode_on",
                         planOn() && shows("##planmode") && !st.activeRun()->running.load());
        next(5, "03_plan");
        break;
    case 5: {
        if (const auto* chip = shotItem("##planmode")) P.input.point = shotPoint(*chip);
        else if (planOn()) return;
        if (planOn() && !P.input.click(P.input.point)) return;
        next(6);
        break;
    }
    case 6:
        composerRowCheck("chip_click_leaves_plan_mode", !planOn() && !shows("##planmode"));
        ui::submitTurn(st, "/plan");
        ui::submitTurn(st, "/plan");
        composerRowCheck("plan_command_toggles", !planOn());
        {
            // A plan asked for during a run waits for it instead of steering into it.
            auto& job = *st.activeRun();
            job.convId = st.activeConvId();
            job.running = true;
            ChatMsg live;
            live.running = true;
            live.ts = chatNowEpoch() - 10.0;
            live.planState.present = live.planState.fromEvent = true;
            live.planState.shape = "checklist";
            live.planState.items = {{"a", "Build the bracket", "", "running", "", "", ""},
                                    {"b", "Check the holes", "", "pending", "", "", ""},
                                    {"c", "Make the drawing", "", "pending", "", "", ""}};
            st.chat.push_back(std::move(live));
            ui::submitTurn(st, "/plan a wall bracket");
            composerRowCheck("plan_request_waits_for_the_run",
                             st.queuedPrompts == std::vector<std::string>{"/plan a wall bracket"} &&
                                 !planOn(), {{"queued", st.queuedPrompts}});
            st.queuedPrompts.clear();
            st.queuedPromptDrafts.clear();
        }
        next(7, "04_running");
        P.settle = 40;
        // At 100% the card's padding is whole pixels, and a time that only just fits never wraps.
        P.uiScale = st.settings.uiScale;
        st.settings.uiScale = 1.25f;
        break;
    case 7: {
        // Every tenth from 10.0 s to 59.9 s, because the digits differ in width. A running time
        // that wraps makes its header taller and pushes the list down inside the card.
        const nlohmann::json *list = nullptr, *card = nullptr;
        const auto& windows = ui::audit::observedWindows();
        for (const auto& w : windows)
            if (w["window"].get<std::string>().find("##agent_overview_body") != std::string::npos)
                list = &w;
        for (const auto& w : windows)
            if (list && w["window"] == (*list)["parent"]) card = &w;
        if (!card) {
            composerRowCheck("task_list_docked_during_a_run", false);
            next(8, "05_task_timer");
            break;
        }
        const float top = (*list)["rect"][1].get<float>() - (*card)["rect"][1].get<float>();
        if (P.timerTick == 0) P.listTop = top;
        const bool moved = std::fabs(top - P.listTop) > 0.5f;
        if (moved || P.timerTick == 500) {
            composerRowCheck("task_list_holds_still_while_the_time_counts", !moved,
                             {{"ticks", P.timerTick}, {"first", P.listTop}, {"now", top}});
            next(8, "05_task_timer");
            break;
        }
        st.chat.back().ts = chatNowEpoch() - (10.02 + 0.1 * P.timerTick++);
        break;
    }
    case 8:
        st.settings.uiScale = P.uiScale;
        st.activeRun()->running = false;
        st.chat.pop_back();
        ui::submitTurn(st, "/plan");
        P.planConv = st.activeConv;
        ui::newConversation(st);
        composerRowCheck("new_conversation_is_not_in_plan_mode", !planOn());
        for (int i = 0; i < (int)st.conversations.size(); ++i)
            if (i != st.activeConv) P.planConv = i;
        ui::switchConversation(st, P.planConv);
        composerRowCheck("plan_mode_stays_with_its_conversation", planOn());
        ui::persistChatHistory(st);
        ui::loadChatHistory(st);
        {
            size_t samples = 0;
            for (const ChatMsg& m : st.chat) samples += m.usage.size();
            composerRowCheck("speed_survives_a_reload", samples == 2, {{"samples", samples}});
        }
        P.done = true;
        P.capture = "scratch/composer_row_shots/06_final.png";
        break;
    }
}

bool composerRowEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_composerRow;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = P.done;
    if (P.done) {
        P.report["ok"] = !P.failed;
        std::ofstream("scratch/composer_row_shots/report.json") << P.report.dump(2) << '\n';
        if (P.failed) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

// Window width for the copilot_ui / copilot_showcase tours: CHUDWARE_WIN_SIZE=WxH keeps its
// width, so the same tour can be captured at a narrow (~800 px) or a wide window; the height
// stays tall enough for the question forms.
static int copilotShotWindowWidth() {
    int shotW = static_cast<int>(ui::metrics::px(1280.0f));
    if (const char* ws = std::getenv("CHUDWARE_WIN_SIZE")) {
        int w = 0, h = 0;
        if (std::sscanf(ws, "%dx%d", &w, &h) == 2 && w >= 640) shotW = w;
    }
    return shotW;
}

static struct CopilotUiShot {
    bool init = false, want = false, done = false, failed = false, workspace = false;
    int step = 0, settle = 0, auditStage = 0;
    double started = 0;
    std::string dir, capture, auditName, originalConv;
    SceneShotInput input;
    nlohmann::json report = {{"checks", nlohmann::json::array()}, {"audits", nlohmann::json::array()}};
} g_cpui;

constexpr const char* kCpWall = "Vertical wall (L-bracket, camera hangs underneath with access to the USB connector)";
constexpr const char* kCpEave = "Under an eave/ceiling (mounted upside down with the servos protected from direct rain)";
constexpr const char* kCpFlat = "Top of a flat surface (railing, ledge, shelf, or a narrow outdoor mounting plate)";
constexpr const char* kCpSeal = "Seal exposed joints against wind-driven rain while keeping the enclosure human-editable";
constexpr const char* kCpDrain = "Leave a drainage route below the servos without creating a pocket that traps water";

static bool cpuiCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_cpui;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("copilot_ui: %s %s\n", ok ? "PASS" : "FAIL", name);
    std::fflush(stdout);
    if (!ok) { P.failed = P.done = true; P.capture = P.dir + "/FAILED.png"; }
    return ok;
}

static bool cpuiRelated(const nlohmann::json& finding) {
    const auto name = finding.value("window", std::string());
    return name.find("Copilot") != std::string::npos || name.find("##ai_ws") != std::string::npos ||
           name.find("##ask") != std::string::npos;
}

static void cpuiAudit(const char* name) {
    g_cpui.auditName = name;
    g_cpui.auditStage = 1;
    g_cpui.settle = 6;
    ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

static void cpuiScrollTo(const char* label) {
    if (shotItem(label, false)) { shotScrollTo(label, nullptr, true); return; }
    // Offscreen auto-height cards may not submit their inputs. Scan the actual viewport with
    // hover + wheel, reversing only at a real boundary until the target is observable.
    static int frames = 0;
    static std::string target;
    static float direction = -1.0f;
    if (target != label) { target = label; direction = -1.0f; frames = 0; }
    for (const auto& w : ui::audit::observedWindows()) {
        const auto name = w.value("window", std::string());
        if ((name.find("/cp_chat_") == std::string::npos &&
             name.find("/##ai_ws_chatlog_") == std::string::npos) ||
            !w.value("wheel_enabled", false)) continue;
        const auto& p = w["wheel_point"];
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(p[0].get<float>(), p[1].get<float>());
        if (w.value("scroll_y", 0.0f) <= 0.5f) direction = -1.0f;
        else if (w.value("scroll_y", 0.0f) >= w.value("scroll_max_y", 0.0f) - 0.5f)
            direction = 1.0f;
        if (frames++ % 4 == 1) io.AddMouseWheelEvent(0.0f, direction);
        return;
    }
}

static bool cpuiClick(const char* label, bool continuation = false) {
    auto& P = g_cpui;
    if (P.input.phase > 0) return P.input.click(P.input.point);
    const auto* item = shotItem(label, true);
    if (!item) { cpuiScrollTo(label); return false; }
    const auto& r = (*item)["full_rect"];
    const auto& clip = (*item)["clip"];
    if (r[1].get<float>() < clip[1].get<float>() - 1.0f ||
        r[3].get<float>() > clip[3].get<float>() + 1.0f) {
        cpuiScrollTo(label); return false;
    }
    auto point = shotPoint(*item);
    if (continuation) {
        if (!cpuiCheck("choice_label_wraps_without_clipping",
                r[3].get<float>() - r[1].get<float>() > ImGui::GetTextLineHeight() * 1.5f &&
                r[2].get<float>() <= clip[2].get<float>() + 1.0f, *item)) return false;
        point.y = r[3].get<float>() - ImGui::GetTextLineHeight() * 0.5f;
        point.x = r[0].get<float>() + ui::metrics::px(35.0f);
    }
    return P.input.click(point);
}

void copilotUiTick(AppState& st) {
    auto& P = g_cpui;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "copilot_ui") == 0;
        if (!P.want) return;
        P.workspace = std::getenv("CHUDWARE_COPILOT_UI_WORKSPACE") != nullptr;
        const char* dir = std::getenv("CHUDWARE_COPILOT_UI_OUT");
        P.dir = dir ? dir : "scratch/copilot_ui_shots";
        std::filesystem::create_directories(P.dir);
        P.started = pipingNow();
    }
    if (!P.want || P.done) return;
    ui::audit::observedItems();
    if (pipingNow() - P.started > 360) {
        cpuiCheck("timeout", false, {{"step", P.step}, {"items", ui::audit::observedItems()},
                                     {"windows", ui::audit::observedWindows()}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty()) return;
    st.activeWorkspace = P.workspace ? AppState::Workspace::AI : AppState::Workspace::Model;
    st.showAIPanel = true;
    if (P.settle > 0) { --P.settle; return; }
    if (P.auditStage == 1) {
        ui::audit::AuditOptions opt; opt.regions = ui::audit::RegionAll;
        if (!ui::audit::begin(P.auditName, opt)) return;
        P.auditStage = 2; return;
    }
    if (P.auditStage == 2) {
        if (ui::audit::active()) return;
        const auto result = ui::audit::lastResult();
        P.report["audits"].push_back(result);
        nlohmann::json related = nlohmann::json::array();
        for (const char* kind : {"conflicts", "overflows"})
            for (const auto& f : result[kind]) if (cpuiRelated(f)) related.push_back(f);
        if (!cpuiCheck(P.auditName.c_str(), related.empty(), related)) return;
        P.capture = P.dir + "/" + P.auditName + ".png";
        P.auditStage = 0; return;
    }
    ImGuiIO& io = ImGui::GetIO();
    auto next = [&](int step, int settle = 4) { P.step = step; P.settle = settle; };
    static AskBatch empty;
    auto& batch = st.chat.empty() || st.chat[0].asks.empty() ? empty : st.chat[0].asks[0];
    switch (P.step) {
    case 0: {
        glfwSetWindowSize(st.win, copilotShotWindowWidth(),
                          static_cast<int>(ui::metrics::px(1100.0f)));
        st.chat.clear();
        st.designStarted = true;
        ChatMsg m;
        m.ts = 1.7e9;
        m.asks.push_back(askBatchFromEvent({{"batch_id", "copilot-responsive"},
            {"agent_id", "Mechanical design and manufacturing review team"},
            {"questions", nlohmann::json::array({
                {{"id", "mount"}, {"kind", "choice"}, {"required", true},
                 {"prompt", "Outdoor + command strips + small/stealthy changes the base. What surface does it stick to?"},
                 {"suggested", "eave"}, {"options", {{{"value", "wall"}, {"label", kCpWall}},
                    {{"value", "eave"}, {"label", kCpEave}}, {{"value", "flat"}, {"label", kCpFlat}}}}},
                {{"id", "weather"}, {"kind", "choice"}, {"multi", true},
                 {"prompt", "Rain exposure and service access?"}, {"options", {
                    {{"value", "seal"}, {"label", kCpSeal}}, {{"value", "drain"}, {"label", kCpDrain}},
                    {{"value", "service-front"}, {"label", "Service access"}},
                    {{"value", "service-rear"}, {"label", "Service access"}}}}},
                {{"id", "offset"}, {"kind", "dimension"}, {"family", "length"},
                 {"prompt", "How much clearance should remain between the roof and the servo horn?"}},
                {{"id", "references"}, {"kind", "file_request"}, {"multiple", true},
                 {"prompt", "Attach mounting reference images or documents."}}
            })}}));
        auto extra = askBatchFromEvent({{"batch_id", "copilot-geometry"}, {"questions", {
            {{"id", "entities"}, {"kind", "geometry_select"}, {"multi", true},
             {"prompt", "Which mounting faces should remain editable?"}, {"targets", {"face", "edge"}}},
            {{"id", "approval"}, {"kind", "approval"},
             {"prompt", "Add a drainage route and retain the original fastener pattern?"},
             {"proposal", "The mounting interface stays unchanged while the drainage slot opens below the servos."}}
        }}});
        extra.questions[0].picks = {
            {"face", "face-one", "", "Outer mounting face with a deliberately long engineering name", nullptr},
            {"edge", "edge-two", "", "Reference edge near the roof and mounting screw clearance", nullptr}};
        m.asks.push_back(std::move(extra));
        st.chat.push_back(std::move(m));
        for (int i = 0; i < 12; ++i) {
            ChatMsg tail; tail.ts = 1.7e9;
            tail.text = "Later transcript entry " + std::to_string(i) +
                ": the mounting interface remains editable and the selected dimensions stay recorded.";
            st.chat.push_back(std::move(tail));
        }
        ui::composerSetText(st, "Review the proposed mounting layout.");
        next(1, 12); break;
    }
    case 1:
        if (cpuiClick(kCpWall, true)) next(2); break;
    case 2:
        if (!cpuiCheck("continuation_line_selects_correct_raw_answer",
                       buildAskAnswers(batch).value("mount", nlohmann::json()) == "wall",
                       buildAskAnswers(batch))) return;
        cpuiAudit("01_wrapped_choices"); next(3); break;
    case 3:
        if (cpuiClick("##other")) next(4); break;
    case 4:
        io.AddInputCharactersUTF8("Adhesive bracket on a railing"); next(5); break;
    case 5:
        if (!cpuiCheck("typing_other_selects_custom_answer",
                askAnswerValue(batch.questions[0]) == "Adhesive bracket on a railing",
                buildAskAnswers(batch))) return;
        cpuiAudit("02_other_input"); next(6); break;
    case 6:
        if (cpuiClick(kCpSeal, true)) next(7); break;
    case 7:
        if (cpuiClick(kCpDrain, true)) next(8); break;
    case 8:
        if (!cpuiCheck("multiselect_retains_distinct_raw_values",
                askAnswerValue(batch.questions[1]) == nlohmann::json::array({"seal", "drain"}),
                buildAskAnswers(batch))) return;
        cpuiAudit("03_multiselect"); next(9); break;
    case 9:
        if (cpuiClick("##dim")) next(10); break;
    case 10:
        io.AddInputCharactersUTF8("12.5"); next(11); break;
    case 11:
        if (cpuiClick("##unit")) next(12); break;
    case 12:
        if (cpuiClick("cm")) next(13); break;
    case 13:
        if (!cpuiCheck("dimension_keeps_typed_value_and_selected_unit",
                askAnswerValue(batch.questions[2]) == nlohmann::json({{"value", 12.5}, {"unit", "cm"}}),
                buildAskAnswers(batch))) return;
        cpuiAudit("04_dimension"); next(14); break;
    case 14:
        if (cpuiClick("##paths")) next(15); break;
    case 15:
        io.AddInputCharactersUTF8("reference/front.png;reference/side.png"); next(16); break;
    case 16:
        if (!cpuiCheck("file_input_keeps_multiple_paths",
                askAnswerValue(batch.questions[3]) == nlohmann::json({{"paths", {"reference/front.png", "reference/side.png"}}}),
                buildAskAnswers(batch))) return;
        cpuiAudit("05_file_request"); next(17); break;
    case 17:
        if (!shotItem("Clear")) { cpuiScrollTo("Clear"); return; }
        cpuiAudit("06_geometry_with_picks"); next(170); break;
    case 170:
        if (cpuiClick("Clear")) next(18); break;
    case 18:
        if (!cpuiCheck("geometry_clear_removes_selected_entities",
                st.chat[0].asks[1].questions[0].picks.empty(), nlohmann::json::object())) return;
        cpuiAudit("06_geometry"); next(19); break;
    case 19:
        if (cpuiClick("Decline")) next(20); break;
    case 20:
        if (!cpuiCheck("approval_decline_is_false",
                askAnswerValue(st.chat[0].asks[1].questions[1]) == false,
                buildAskAnswers(st.chat[0].asks[1]))) return;
        next(200); break;
    case 200:
        if (cpuiClick("Approve")) next(21); break;
    case 21:
        if (!cpuiCheck("approval_can_change_to_true",
                askAnswerValue(st.chat[0].asks[1].questions[1]) == true,
                buildAskAnswers(st.chat[0].asks[1]))) return;
        cpuiAudit("07_approval"); next(22); break;
    case 22: {
        if (P.input.phase > 0) {
            if (P.input.click(P.input.point)) next(23, 8);
            break;
        }
        const auto* latest = shotItem("Jump to latest");
        if (!latest) { cpuiScrollTo(kCpWall); return; }
        const auto& r = (*latest)["full_rect"];
        bool clear = true;
        for (const auto& item : ui::audit::observedItems()) {
            if (!item.value("visible", false) || item.value("window", "").find("##ask") == std::string::npos) continue;
            const auto& q = item["rect"];
            clear &= q[2].get<float>() <= r[0].get<float>() || q[0].get<float>() >= r[2].get<float>() ||
                     q[3].get<float>() <= r[1].get<float>() || q[1].get<float>() >= r[3].get<float>();
        }
        if (!cpuiCheck("latest_footer_never_overlaps_question_controls", clear, *latest)) return;
        if (cpuiClick("Jump to latest")) next(23, 8);
        break;
    }
    case 23: {
        const char* region = P.workspace ? "aiws.chatlog" : "copilot.panel";
        if (!cpuiCheck("latest_click_reaches_tail_and_hides_action",
                       ui::chatLogAtBottom(region) && !shotItem("Jump to latest"),
                       {{"at_bottom", ui::chatLogAtBottom(region)}})) return;
        for (auto& b : st.chat[0].asks)
            applyAskAnswerEvent(b, {{"source", "user"}, {"answers", buildAskAnswers(b)}});
        next(24); break;
    }
    case 24: {
        const auto& windows = ui::audit::observedWindows();
        const auto summary = std::find_if(windows.begin(), windows.end(), [](const auto& w) {
            const auto& r = w["rect"];
            return w.value("window", "").find("##ask_done") != std::string::npos &&
                   r[3].template get<float>() - r[1].template get<float>() > ImGui::GetTextLineHeight() * 4.0f;
        });
        if (summary == windows.end()) { cpuiScrollTo("##ask_done"); return; }
        cpuiAudit("08_answered_summary"); next(25); break;
    }
    case 25:
        glfwSetWindowSize(st.win, static_cast<int>(ui::metrics::px(1280.0f)),
                          static_cast<int>(ui::metrics::px(580.0f)));
        next(26, 14); break;
    case 26: {
        const nlohmann::json* prompt = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", "").find("##aiprompt") == 0 && item.value("visible", false)) { prompt = &item; break; }
        if (!cpuiCheck("short_window_keeps_composer_inside_clip", prompt &&
                (*prompt)["full_rect"][3].get<float>() <= (*prompt)["clip"][3].get<float>() + 1.0f,
                prompt ? *prompt : ui::audit::observedItems())) return;
        cpuiAudit("09_short_window"); next(27); break;
    }
    case 27:
        if (P.workspace) { next(46); break; }
        cpuiAudit("10_compact_header");
        P.originalConv = st.activeConvId();
        next(28); break;
    case 28:
        if (cpuiClick("##hdr_tasks")) next(29); break;
    case 29:
        if (!cpuiCheck("header_tasks_opens_its_view", st.showTaskList &&
                !st.showSessionsPicker && !st.showArtifacts, nlohmann::json::object())) return;
        next(30); break;
    case 30:
        if (cpuiClick("##hdr_chat")) next(31); break;
    case 31:
        if (cpuiClick("##hdr_arts")) next(32); break;
    case 32:
        if (!cpuiCheck("header_artifacts_opens_its_view", st.showArtifacts &&
                !st.showTaskList && !st.showSessionsPicker, nlohmann::json::object())) return;
        next(33); break;
    case 33:
        if (cpuiClick("##hdr_chat")) next(34); break;
    case 34:
        if (cpuiClick("##hdr_sess")) next(35); break;
    case 35:
        if (!cpuiCheck("header_sessions_opens_its_view", st.showSessionsPicker &&
                !st.showTaskList && !st.showArtifacts, nlohmann::json::object())) return;
        next(36); break;
    case 36:
        if (cpuiClick("##hdr_chat")) next(37); break;
    case 37:
        if (cpuiClick("##hdr_gear")) next(38); break;
    case 38:
        if (!cpuiCheck("header_settings_opens_its_view", st.showAISettingsOverlay &&
                !st.showSessionsPicker && !st.showArtifacts, nlohmann::json::object())) return;
        next(39); break;
    case 39:
        if (cpuiClick("##hdr_chat")) next(40); break;
    case 40:
        if (cpuiClick("##cp_collapse")) next(41); break;
    case 41:
        if (!cpuiCheck("header_collapse_remains_reachable", st.settings.copilotCollapsed,
                        nlohmann::json::object())) return;
        cpuiAudit("11_collapsed_header"); next(42); break;
    case 42:
        if (cpuiClick("##cp_collapse")) next(43); break;
    case 43:
        if (!cpuiCheck("header_expand_restores_panel", !st.settings.copilotCollapsed,
                        nlohmann::json::object())) return;
        next(44); break;
    case 44:
        if (cpuiClick("##hdr_new")) next(45); break;
    case 45:
        if (!cpuiCheck("header_new_chat_starts_new_session", st.activeConvId() != P.originalConv &&
                st.chat.empty() && ui::composerText(st).empty() && st.pendingInlineImagePaths.empty(),
                {{"previous", P.originalConv}, {"active", st.activeConvId()}})) return;
        next(46); break;
    // ---- composer model picker / effort menu: one click opens, Esc closes, a click back
    // into the box focuses it and keeps the keystrokes (live web demo, 2026-12-16).
    case 46: {
        // Demo-lane shaped rows (Claude first, then free models); synthetic, no network.
        std::vector<ui::BridgeModelMeta> models;
        auto add = [&](const char* provider, const char* id, const char* name) {
            ui::BridgeModelMeta m;
            m.provider = provider; m.id = id; m.name = name;
            m.reasoningEffortsKnown = true;
            m.reasoningEfforts = {"low", "medium", "high", "xhigh", "max"};
            m.visionKnown = true; m.vision = true;
            models.push_back(std::move(m));
        };
        add("anthropic", "claude-sonnet-5-5", "Claude Sonnet 5.5");
        add("anthropic", "claude-opus-5-5", "Claude Opus 5.5");
        add("anthropic", "claude-haiku-5-5", "Claude Haiku 5.5");
        add("nvidia", "nvidia/nemotron-3-ultra-550b-a55b", "Nemotron 3 Ultra");
        add("openrouter", "google/gemma-4-31b-it:free", "Gemma 4 31B");
        ui::setModelSettingsScenarioCatalog(st, std::move(models));
        st.signedInBridgeProviders = {"anthropic", "nvidia", "openrouter"};
        st.settings.composerFollowRoles = false;
        st.settings.ompProvider = "anthropic";
        std::snprintf(st.settings.model, sizeof(st.settings.model), "%s", "claude-sonnet-5-5");
        ui::composerSetText(st, std::string());
        next(47, 10); break;
    }
    case 47:
        if (cpuiClick("##model")) next(48, 6); break;
    case 48:
        if (!cpuiCheck("model_picker_opens_on_one_click", shotItem("##modelsearch") != nullptr,
                       nlohmann::json::object())) return;
        if (!cpuiCheck("model_picker_lists_catalog_rows", shotItem("Claude Opus 5.5", false) != nullptr,
                       ui::audit::observedItems())) return;
        cpuiAudit("12_model_picker"); next(49); break;
    case 49:
        if (P.input.key(ImGuiKey_Escape)) next(50, 6); break;
    case 50:
        if (!cpuiCheck("escape_closes_model_picker", shotItem("##modelsearch", false) == nullptr,
                       nlohmann::json::object())) return;
        next(51); break;
    case 51: {
        // Picker just closed: ONE click into the composer box focuses it and keeps keystrokes.
        if (P.input.phase > 0) { if (P.input.click(P.input.point)) next(52, 2); break; }
        const nlohmann::json* prompt = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", "").find("##aiprompt") == 0 && item.value("visible", false)) { prompt = &item; break; }
        if (!prompt) return;
        if (P.input.click(shotPoint(*prompt))) next(52, 2);
        break;
    }
    case 52:
        io.AddInputCharactersUTF8("hello"); next(53); break;
    case 53:
        if (!cpuiCheck("first_click_after_picker_focuses_composer", ui::composerText(st) == "hello",
                       {{"text", ui::composerText(st)}})) return;
        next(54); break;
    case 54:
        if (cpuiClick("##model")) next(55, 6); break;
    case 55:
        if (!cpuiCheck("model_picker_reopens_on_one_click", shotItem("##modelsearch") != nullptr,
                       nlohmann::json::object())) return;
        next(550); break;
    case 550:
        // Outside the picker (the drop-up covers the box itself in a short window). The AI page has
        // no chat header; its session list is always clear of the picker.
        if (cpuiClick(P.workspace ? "##pick" : "##hdr_chat")) next(551, 6); break;
    case 551:
        if (!cpuiCheck("outside_click_closes_model_picker", shotItem("##modelsearch", false) == nullptr,
                       nlohmann::json::object())) return;
        next(56); break;
    case 56: {
        const nlohmann::json* model = shotItem("##model");
        if (!model && P.input.phase == 0) return;
        const std::string window = model ? (*model)["window"].get<std::string>() : std::string();
        if (P.input.phase > 0) { if (P.input.click(P.input.point)) next(57, 6); break; }
        const nlohmann::json* effort = shotItem("Medium", true, window.c_str());
        if (!effort) effort = shotItem("Default", true, window.c_str());
        if (!cpuiCheck("effort_control_present", effort != nullptr, ui::audit::observedItems())) return;
        if (P.input.click(shotPoint(*effort))) next(57, 6);
        break;
    }
    case 57:
        if (!cpuiCheck("effort_menu_opens_on_one_click", shotItem("Extra high") != nullptr,
                       nlohmann::json::object())) return;
        cpuiAudit("13_effort_menu"); next(58); break;
    case 58:
        if (P.input.key(ImGuiKey_Escape)) next(59, 6); break;
    case 59:
        if (!cpuiCheck("escape_closes_effort_menu", shotItem("Extra high", false) == nullptr,
                       nlohmann::json::object())) return;
        next(60); break;
    case 60:
        P.report["ok"] = true; P.done = true; P.capture = P.dir + "/final.png"; break;
    }
}

bool copilotUiEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& P = g_cpui;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture); P.capture.clear();
    }
    std::ofstream out(P.dir + "/report.json", std::ios::trunc); out << P.report.dump(2) << '\n';
    swapScenarioFrame(st.win);
    done = P.done;
    if (!out || (done && P.failed)) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}

// CHUDWARE_SHOT=copilot_showcase: offline, self-checking tour of the Copilot column surfaces
// (transcript rows, pinned queued messages, Artifacts, Sessions, Quick settings) at the default
// and ~320 px widths and, when the theme is not fixed by CHUDWARE_THEME, in the light theme.
// Same machinery as copilot_ui: every capture first runs the ui audit and fails on conflicts or
// overflows in Copilot windows; report.json is rewritten whenever a check/audit/capture lands and
// any failure exits non-zero. Nothing here talks to a network, provider or agent: the transcript
// is built through the real event folds (feedTurnActivity / feedAskEvent), the "live" run is a
// JobState no worker ever services, and every artifact is a real file under <out>/assets.
static struct CopilotShowcaseShot {
    bool init = false, want = false, done = false, failed = false, began = false, dirty = false;
    bool hold = false, popups = false, seeded = false, checked = false, lightPass = false;
    int step = 0, settle = 0, auditStage = 0, tries = 0;
    size_t seedCount = 0;
    double started = 0, stepStarted = 0, holdUntil = 0;
    float narrowWindowW = 0.0f;
    std::string dir, assets, capture, auditName, waiting, originalTheme, deferred;
    std::vector<std::string> files;   // iso.png, front.png, .step, bom.csv, drawing.pdf, drawing.dxf
    ImVec2 holdPoint{0.0f, 0.0f};     // pointer parked here every frame while `hold` is set
    SceneShotInput input;
    nlohmann::json report = {{"scenario", "copilot_showcase"}, {"ok", false},
                             {"checks", nlohmann::json::array()}, {"audits", nlohmann::json::array()},
                             {"captures", nlohmann::json::array()}, {"notes", nlohmann::json::array()}};
} g_csc;

constexpr const char* kCscQueued0 = "Then export the drawing as PDF and DXF and attach the bill of materials.";
constexpr const char* kCscQueued1 =
    "After that, check every flange edge against the 3 mm wall minimum before anything goes to the printer.";

static bool cscCheck(const char* name, bool ok, const nlohmann::json& evidence = nlohmann::json::object()) {
    auto& P = g_csc;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    P.dirty = true;
    std::printf("copilot_showcase: %s %s\n", ok ? "PASS" : "FAIL", name);
    std::fflush(stdout);
    if (!ok) {
        P.report["failure"] = name;
        P.failed = P.done = true;
        P.capture = P.dir + "/FAILED.png";
    }
    return ok;
}

// A check whose failure must not cost the remaining captures: it is recorded and printed now and
// fails the run once every capture has been taken.
static bool cscDeferred(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_csc;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    P.dirty = true;
    std::printf("copilot_showcase: %s %s%s\n", ok ? "PASS" : "FAIL", name, ok ? "" : " (fails the run at the end)");
    std::fflush(stdout);
    if (!ok && P.deferred.empty()) P.deferred = name;
    return ok;
}

// A recorded observation that never fails the run (the report lists it under "observations").
static void cscObserve(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_csc;
    if (!P.report.contains("observations")) P.report["observations"] = nlohmann::json::array();
    P.report["observations"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    P.dirty = true;
    std::printf("copilot_showcase: %s %s (observation)\n", ok ? "PASS" : "NOTE", name);
    std::fflush(stdout);
}

static bool cscRelated(const nlohmann::json& finding) {
    const auto name = finding.value("window", std::string());
    return name.find("Copilot") != std::string::npos || name.find("##ai_ws") != std::string::npos ||
           name.find("##ask") != std::string::npos ||
           (g_csc.popups && name.find("##Popup") != std::string::npos);
}

// Audit the next frames, then capture `name`.png. `keepPointer` leaves the pointer parked on
// holdPoint (hover and open-menu captures); otherwise it leaves the window so no hover state
// bleeds into the picture. `seconds` of ImGui time must pass first: tweens, entrance staggers and
// async thumbnail decodes all run on it.
static void cscAudit(const char* name, bool keepPointer = false, double seconds = 0.6) {
    auto& P = g_csc;
    P.auditName = name;
    P.auditStage = 1;
    P.settle = std::max(P.settle, 6);
    P.holdUntil = std::max(P.holdUntil, ImGui::GetTime() + seconds);
    P.hold = keepPointer;
    if (!keepPointer) ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
}

// Labelled Copilot/popup items, for the report when a step cannot be completed.
static nlohmann::json cscEvidence() {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : ui::audit::observedItems()) {
        if (out.size() >= 200) break;
        const auto window = item.value("window", std::string());
        if (window.find("Copilot") == std::string::npos && window.find("##Popup") == std::string::npos)
            continue;
        out.push_back({{"label", item["label"]}, {"window", item["window"]}, {"visible", item["visible"]},
                       {"enabled", item["enabled"]}, {"rect", item["full_rect"]}});
    }
    return out;
}

// Observed items called `label` (optionally inside windows whose name contains `window`), top to
// bottom. `anyEnabled` keeps disabled controls: offline pickers are legitimately unavailable.
static std::vector<const nlohmann::json*> cscItems(const char* label, const char* window = nullptr,
                                            bool visibleOnly = true, bool anyEnabled = false) {
    std::vector<const nlohmann::json*> out;
    for (const auto& item : ui::audit::observedItems()) {
        if (!anyEnabled && !item.value("enabled", true)) continue;
        if (!shotLabel(item, label)) continue;
        if (window && item["window"].get_ref<const std::string&>().find(window) == std::string::npos)
            continue;
        if (visibleOnly) {
            if (!item.value("visible", false)) continue;
            const auto& r = item["rect"];
            if (r[2].get<float>() - r[0].get<float>() < 6.0f || r[3].get<float>() - r[1].get<float>() < 6.0f)
                continue;
        }
        out.push_back(&item);
    }
    std::stable_sort(out.begin(), out.end(), [](const nlohmann::json* a, const nlohmann::json* b) {
        const auto& ra = (*a)["rect"];
        const auto& rb = (*b)["rect"];
        if (ra[1].get<float>() != rb[1].get<float>()) return ra[1].get<float>() < rb[1].get<float>();
        return ra[0].get<float>() < rb[0].get<float>();
    });
    return out;
}

static const nlohmann::json* cscItem(const char* label, const char* window = nullptr, size_t nth = 0,
                              bool visibleOnly = true, bool anyEnabled = false) {
    const auto items = cscItems(label, window, visibleOnly, anyEnabled);
    return items.size() > nth ? items[nth] : nullptr;
}

// Click the nth visible `label` through the real pointer path (move, press, release, settle).
static bool cscClick(const char* label, const char* window = nullptr, size_t nth = 0) {
    auto& P = g_csc;
    if (P.input.phase > 0) return P.input.click(P.input.point);
    const nlohmann::json* item = cscItem(label, window, nth);
    if (!item) return false;
    P.hold = false;
    return P.input.click(shotPoint(*item));
}

static bool cscInside(const nlohmann::json& item) {
    const auto& r = item["full_rect"];
    const auto& c = item["clip"];
    return r[0].get<float>() >= c[0].get<float>() - 1.0f && r[1].get<float>() >= c[1].get<float>() - 1.0f &&
           r[2].get<float>() <= c[2].get<float>() + 1.0f && r[3].get<float>() <= c[3].get<float>() + 1.0f;
}

static bool cscApart(const nlohmann::json& a, const nlohmann::json& b) {
    const auto& ra = a["full_rect"];
    const auto& rb = b["full_rect"];
    return ra[2].get<float>() <= rb[0].get<float>() + 0.5f || rb[2].get<float>() <= ra[0].get<float>() + 0.5f ||
           ra[3].get<float>() <= rb[1].get<float>() + 0.5f || rb[3].get<float>() <= ra[1].get<float>() + 0.5f;
}

// The scrolling child of a Copilot view (the window whose name ends in `fragment` + its id).
static const nlohmann::json* cscPane(const char* fragment) {
    const size_t length = std::strlen(fragment);
    for (const auto& w : ui::audit::observedWindows()) {
        const auto& name = w["window"].get_ref<const std::string&>();
        const size_t at = name.find(fragment);
        if (at != std::string::npos && name.find('/', at + length) == std::string::npos) return &w;
    }
    return nullptr;
}

// Real wheel input over the scrolling child named `fragment`, reversing at either end.
static void cscScan(const char* fragment) {
    static int frames = 0;
    static float direction = -1.0f;
    const nlohmann::json* pane = cscPane(fragment);
    if (!pane || !pane->value("wheel_enabled", false)) return;
    const auto& p = (*pane)["wheel_point"];
    auto& io = ImGui::GetIO();
    io.AddMousePosEvent(p[0].get<float>(), p[1].get<float>());
    if (pane->value("scroll_y", 0.0f) <= 0.5f) direction = -1.0f;
    else if (pane->value("scroll_y", 0.0f) >= pane->value("scroll_max_y", 0.0f) - 0.5f) direction = 1.0f;
    if (frames++ % 4 == 1) io.AddMouseWheelEvent(0.0f, direction);
}

// Wheel the transcript to its first row (top) or its tail; true once it sits there.
static bool cscChatWheel(bool top) {
    const nlohmann::json* pane = cscPane("/cp_chat_");
    if (!pane || !pane->value("wheel_enabled", false)) return false;
    const float y = pane->value("scroll_y", 0.0f), maxY = pane->value("scroll_max_y", 0.0f);
    if (top ? y <= 0.5f : y >= maxY - 0.5f) return true;
    static int frames = 0;
    const auto& p = (*pane)["wheel_point"];
    auto& io = ImGui::GetIO();
    io.AddMousePosEvent(p[0].get<float>(), p[1].get<float>());
    if (frames++ % 4 == 1) io.AddMouseWheelEvent(0.0f, top ? 2.0f : -2.0f);
    return false;
}

// The answered-question summary card is on screen (same detector as copilot_ui).
static bool cscAskSummaryVisible() {
    for (const auto& w : ui::audit::observedWindows()) {
        if (w.value("window", std::string()).find("##ask_done") == std::string::npos) continue;
        const auto& r = w["rect"];
        if (r[3].get<float>() - r[1].get<float>() > ImGui::GetTextLineHeight() * 4.0f) return true;
    }
    return false;
}

static bool cscAskSummaryReady() {
    if (cscAskSummaryVisible()) return true;
    cpuiScrollTo("##ask_done");
    return false;
}

// Visible Copilot items whose label is a status glyph (the transcript rows' check/cross marks
// were removed; the status now lives in the row's colour and wording).
static nlohmann::json cscStatusGlyphItems() {
    static const char* const kGlyphs[] = {"\xe2\x9c\x93", "\xe2\x9c\x94", "\xe2\x9c\x97", "\xe2\x9c\x98",
                                          "\xe2\x9c\x95", "\xe2\x9c\x96", "\xe2\x9c\x85", "\xe2\x9d\x8c"};
    nlohmann::json out = nlohmann::json::array();
    for (const auto& item : ui::audit::observedItems()) {
        if (!item.value("visible", false) ||
            item.value("window", std::string()).find("Copilot") == std::string::npos) continue;
        bool found = false;
        for (const char* key : {"label", "native_label"}) {
            const std::string text = item.value(key, std::string());
            for (const char* glyph : kGlyphs) found = found || text.find(glyph) != std::string::npos;
        }
        if (found) out.push_back(item);
    }
    return out;
}

static bool cscWriteRenderPng(const std::string& path, int w, int h, int variant) {
    std::vector<unsigned char> px(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
    const float holeX[4] = {0.27f, 0.73f, 0.27f, 0.73f};
    const float holeY[4] = {0.37f, 0.37f, 0.63f, 0.63f};
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(w);
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(h);
            float r = 0.10f + 0.10f * v, g = 0.13f + 0.11f * v, b = 0.18f + 0.14f * v;
            if (variant) { r += 0.10f; g += 0.04f; b -= 0.04f; }
            if (u > 0.16f && u < 0.84f && v > 0.28f && v < 0.72f) {
                const float s = 0.82f - 0.28f * (v - 0.28f) / 0.44f;
                r = s; g = s; b = s * (variant ? 0.88f : 1.0f);
                for (int k = 0; k < 4; ++k) {
                    const float dx = (u - holeX[k]) * static_cast<float>(w);
                    const float dy = (v - holeY[k]) * static_cast<float>(h);
                    if (dx * dx + dy * dy < 49.0f) r = g = b = 0.09f;
                }
                if (u > 0.40f && u < 0.60f && v > 0.38f && v < 0.62f) { r = 0.15f; g = 0.17f; b = 0.22f; }
            }
            const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
            px[i + 0] = static_cast<unsigned char>(std::clamp(r, 0.0f, 1.0f) * 255.0f);
            px[i + 1] = static_cast<unsigned char>(std::clamp(g, 0.0f, 1.0f) * 255.0f);
            px[i + 2] = static_cast<unsigned char>(std::clamp(b, 0.0f, 1.0f) * 255.0f);
            px[i + 3] = 255;
        }
    }
    return stbi_write_png(path.c_str(), w, h, 4, px.data(), w * 4) != 0;
}

// Real files in a private directory under the output root, so the Artifacts view stats real
// sizes/ages and the image tiles decode a real PNG.
static bool cscWriteAssets() {
    namespace fs = std::filesystem;
    auto& P = g_csc;
    std::error_code ec;
    fs::remove_all(P.assets, ec);
    fs::create_directories(P.assets, ec);
    if (ec) return false;
    P.files = {P.assets + "/servo_bracket_iso.png", P.assets + "/servo_bracket_front.png",
               P.assets + "/servo_bracket.step", P.assets + "/servo_bracket_bom.csv",
               P.assets + "/servo_bracket_drawing.pdf", P.assets + "/servo_bracket_drawing.dxf"};
    bool ok = cscWriteRenderPng(P.files[0], 192, 144, 0);
    ok = cscWriteRenderPng(P.files[1], 192, 144, 1) && ok;
    const auto text = [](const std::string& path, const char* body) {
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f << body;
        f.flush();
        return static_cast<bool>(f);
    };
    ok = text(P.files[2], "ISO-10303-21;\nHEADER;\nFILE_DESCRIPTION(('copilot showcase stub'),'2;1');\n"
                          "FILE_NAME('servo_bracket.step','2026-11-04T00:00:00',(''),(''),'','','');\n"
                          "FILE_SCHEMA(('AUTOMOTIVE_DESIGN'));\nENDSEC;\nDATA;\nENDSEC;\nEND-ISO-10303-21;\n") && ok;
    ok = text(P.files[3], "item,qty,material\nbracket,1,PETG\nM3x8 screw,4,steel\nM3 nut,4,steel\n") && ok;
    ok = text(P.files[4], "%PDF-1.4\n1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n"
                          "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n"
                          "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] >>\nendobj\n"
                          "trailer\n<< /Root 1 0 R >>\n%%EOF\n") && ok;
    ok = text(P.files[5], "0\nSECTION\n2\nENTITIES\n0\nENDSEC\n0\nEOF\n") && ok;
    return ok;
}

// A finished assistant turn through the real feed folds: finished tool rows, one failed row with
// its cause, a Thinking row with detail, an answered question batch and closing prose.
static void cscSeedTranscript(AppState& st) {
    auto& P = g_csc;
    st.chat.clear();
    st.designStarted = true;
    const double now = chatNowEpoch();
    ChatMsg user;
    user.fromUser = true;
    user.ts = now - 420.0;
    user.text = "Design a bracket for the MG996R servo with four M3 holes and 3 mm walls, then give me "
                "the drawing and the bill of materials.";
    st.chat.push_back(std::move(user));
    ChatMsg turn;
    turn.ts = now - 400.0;
    st.chat.push_back(std::move(turn));
    ChatMsg& A = st.chat.back();
    const nlohmann::json none = nullptr;
    const auto tool = [&](const char* id, const char* name, const char* target, const char* args, int ms,
                          bool ok, const char* error, const nlohmann::json& artifacts) {
        nlohmann::json ev = {{"id", id}, {"tool_name", name}, {"target", target},
                             {"args_preview", args}, {"latency_ms", ms}, {"ok", ok}};
        if (error && *error) ev["error_preview"] = error;
        if (artifacts.is_array()) ev["artifacts"] = artifacts;
        ::feedTurnActivity(A, "agent.tool_call", ev);
    };
    ::feedTurnActivity(A, "status", {{"phase", "notice"}, {"lasting", true},
        {"text", "The Copilot follows instructions that come with the project Pump housing: AGENTS.md, "
                 ".agent/rules/units.md and 1 more. Turn off: Settings > AI > Memory."}});
    ::feedTurnActivity(A, "agent.thought", {{"parent_id", "th-1"},
        {"text", "The MG996R body is 40.7 x 19.7 x 42.9 mm and its mounting ears sit 10 mm off the shaft "
                 "axis. The bracket needs a 3 mm base with four M3 clearance holes on the 49.5 mm ear "
                 "pattern and an asymmetric flange for the horn. I will read the servo reference first, "
                 "then build the base and the flange as separate features so the hole pattern stays "
                 "editable."}});
    for (ActivityItem& row : A.activity)
        if (row.rowKind == 2) { row.userToggled = true; row.expanded = true; }
    tool("t-read", "read", "servo_mg996r.step+", "{\"path\": \"servo_mg996r.step+\"}", 84, true, "", none);
    tool("t-bash", "bash", "exports/", "{\"command\": \"ls -1 exports/\"}", 31, true, "", none);
    tool("t-eval", "eval", "bracket parameters",
         "base = (40.7, 19.7, 3.0)\nears = 49.5\nprint(base, ears)", 212, true, "", none);
    tool("t-base", "add_features", "bracket_base",
         "{\"features\": [\"base_plate\", \"m3_hole_pattern\"]}", 640, true, "", none);
    tool("t-verify", "verify_battery", "bracket_base", "{\"checks\": [\"interface\", \"wall\"]}", 1180, false,
         "interface_check failed: M3 hole 2 intersects the servo ear by 0.35 mm "
         "(wall 2.65 mm, minimum 3 mm).", none);
    ::feedAskEvent(st.chat, &A, "agent.question", {{"batch_id", "showcase-ask-1"},
        {"questions", nlohmann::json::array({
            {{"id", "layout"}, {"kind", "choice"}, {"required", true}, {"suggested", "ear"},
             {"prompt", "Hole 2 hits the servo ear. Which layout should the bracket keep?"},
             {"options", nlohmann::json::array({
                 {{"value", "ear"}, {"label", "Clamp the mounting ears and move the pattern 0.5 mm out"}},
                 {{"value", "base"}, {"label", "Mount through the base plate instead"}}})}},
            {{"id", "keep"}, {"kind", "approval"},
             {"prompt", "Keep the original M3 fastener pattern?"},
             {"proposal", "The pattern stays on the 49.5 mm ear spacing; only the flange geometry changes."}}
        })}});
    tool("t-flange", "add_features", "flange and hole pattern",
         "{\"features\": [\"flange\", \"m3_hole_pattern\"]}", 710, true, "", none);
    {
        nlohmann::json ev = {{"id", "t-render"}, {"tool_name", "render_part"}, {"target", "iso and front views"},
                             {"args_preview", "{\"views\": [\"iso\", \"front\"]}"}, {"latency_ms", 1420},
                             {"ok", true}, {"image_caption", "Iso and front renders of servo_bracket."},
                             {"artifacts", nlohmann::json::array({{{"path", P.files[0]}, {"kind", "image"}},
                                                                  {{"path", P.files[1]}, {"kind", "image"}}})}};
        ::feedTurnActivity(A, "agent.tool_call", ev);
    }
    tool("t-step", "export_part", "servo_bracket.step", "{\"format\": \"step\"}", 380, true, "",
         nlohmann::json::array({{{"path", P.files[2]}, {"kind", "file"}}}));
    tool("t-drawing", "export_drawing", "servo_bracket_drawing", "{\"formats\": [\"pdf\", \"dxf\"]}", 930, true, "",
         nlohmann::json::array({{{"path", P.files[4]}, {"kind", "file"}},
                                {{"path", P.files[5]}, {"kind", "file"}},
                                {{"path", P.files[3]}, {"kind", "file"}}}));
    ::feedAskEvent(st.chat, nullptr, "agent.answer", {{"batch_id", "showcase-ask-1"}, {"source", "user"},
        {"answers", {{"layout", "ear"}, {"keep", true}}}});
    A.text = "Built the servo bracket: a 3 mm PETG base with four M3 clearance holes on the 49.5 mm ear "
             "pattern and an asymmetric flange that clears the horn. The first verification failed on hole 2 "
             "(0.35 mm into the ear); after you chose the ear-clamp layout I moved the pattern 0.5 mm outward "
             "and it passes. The STEP export, a PDF and DXF drawing and the bill of materials are saved next to "
             "the part.";
    P.seedCount = st.chat.size();
    markChatHistoryDirty();
}

// At least four sessions spanning Today / Yesterday / Earlier, one with a raw "[Image #1]" title,
// re-asserted every frame once seeded (the panel's own sync can drop parked demo rows).
static void cscSeedSessions(AppState& st) {
    ui::ensureConversations(st);
    const std::string project = ui::convProjectDir(st);
    if (st.activeConv >= 0 && st.activeConv < static_cast<int>(st.conversations.size())) {
        Conversation& active = st.conversations[static_cast<size_t>(st.activeConv)];
        active.title = "MG996R servo bracket";
        active.projectDir = project;
    }
    const double now = chatNowEpoch();
    double midnight = now - 3.0 * 3600.0;
    std::tm local{};
    if (chudware::util::localTime(static_cast<std::time_t>(now), local)) {
        local.tm_hour = local.tm_min = local.tm_sec = 0;
        local.tm_isdst = -1;
        midnight = static_cast<double>(std::mktime(&local));
    }
    struct Seed { const char* title; double ts; int messages; };
    const Seed seeds[] = {
        {"[Image #1]modify this part so it fits the Bracket + FEA study",
         std::min(now - 1.0, std::max(midnight + 5.0, now - 3.0 * 3600.0)), 6},
        {"Gearbox housing revision", midnight - 12.0 * 3600.0, 14},
        {"Knurled hex standoff", midnight - 4.0 * 86400.0 + 10.0 * 3600.0, 8},
        {"Camera gimbal sensor mount, rev C with the cable strain relief", midnight - 12.0 * 86400.0 + 14.0 * 3600.0, 22},
        {"Reverse-engineer the legacy actuator housing from the scanned point cloud and rebuild it as "
         "editable parametric features", midnight - 40.0 * 86400.0 + 8.0 * 3600.0, 3},
    };
    for (const Seed& seed : seeds) {
        auto it = std::find_if(st.conversations.begin(), st.conversations.end(),
                               [&](const Conversation& c) { return c.title == seed.title; });
        if (it != st.conversations.end()) {
            it->projectDir = project;
            continue;
        }
        Conversation c;
        c.id = ui::newConvId(st);
        c.title = seed.title;
        c.projectDir = project;
        for (int m = 0; m < seed.messages; ++m) {
            ChatMsg msg;
            msg.fromUser = (m % 2) == 0;
            msg.text = msg.fromUser ? "Showcase prompt." : "Showcase reply.";
            msg.ts = seed.ts - static_cast<double>(seed.messages - 1 - m) * 60.0;
            c.msgs.push_back(std::move(msg));
        }
        st.conversations.push_back(std::move(c));
    }
}

// Sessions rows: stacked without overlap, each kebab beside (never over) its row button.
static bool cscSessionsGeometry(nlohmann::json& evidence) {
    const auto picks = cscItems("##pick", "cp_sessions");
    const auto mores = cscItems("##more", "cp_sessions");
    bool ok = picks.size() >= 4 && picks.size() == mores.size();
    nlohmann::json rows = nlohmann::json::array();
    for (size_t i = 0; ok && i < picks.size(); ++i) {
        const auto& p = (*picks[i])["full_rect"];
        const auto& m = (*mores[i])["full_rect"];
        const bool stacked = i == 0 || p[1].get<float>() >= (*picks[i - 1])["full_rect"][3].get<float>() - 0.5f;
        const bool kebab = m[1].get<float>() >= p[1].get<float>() - 0.5f &&
                           m[3].get<float>() <= p[3].get<float>() + 0.5f &&
                           m[0].get<float>() >= p[2].get<float>() - 0.5f;
        const bool usable = p[2].get<float>() - p[0].get<float>() >= ui::metrics::px(40.0f);
        rows.push_back({{"pick", p}, {"more", m}, {"stacked", stacked}, {"kebab_beside_row_button", kebab},
                        {"usable", usable}});
        ok = stacked && kebab && usable;
    }
    evidence = {{"rows", rows}, {"picks", picks.size()}, {"kebabs", mores.size()}};
    return ok;
}

// No "[Image #N]" text anywhere a title is observable, while the raw marker really is in a title
// and the title formatter removes it (row titles are painted straight onto the draw list).
static bool cscSessionTitlesClean(AppState& st, nlohmann::json& evidence) {
    nlohmann::json offenders = nlohmann::json::array();
    for (const auto& item : ui::audit::observedItems())
        for (const char* key : {"label", "native_label"})
            if (item.value(key, std::string()).find("[Image #") != std::string::npos) offenders.push_back(item);
    bool rawMarker = false, stripped = true;
    for (const Conversation& c : st.conversations) {
        rawMarker = rawMarker || c.title.find("[Image #") != std::string::npos;
        const std::string shown = ui::copilot::stripInlineImageMarkers(c.title);
        stripped = stripped && !shown.empty() && shown.find("[Image #") == std::string::npos;
    }
    evidence = {{"observed_items_with_marker", offenders}, {"a_raw_title_carries_the_marker", rawMarker},
                {"formatted_titles_clean", stripped}};
    return offenders.empty() && rawMarker && stripped;
}

static nlohmann::json cscWindowSize(float scale = 1.0f) {
    const ImGuiWindow* column = ImGui::FindWindowByName("Copilot###AI");
    return {{"width", column ? column->Size.x / scale : 0.0f}, {"height", column ? column->Size.y / scale : 0.0f}};
}

void copilotShowcaseTick(AppState& st) {
    auto& P = g_csc;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "copilot_showcase") == 0;
        if (!P.want) return;
        const char* dir = std::getenv("CHUDWARE_COPILOT_SHOWCASE_OUT");
        P.dir = dir && *dir ? dir : "scratch/copilot_showcase_shots";
        std::error_code ec;
        std::filesystem::create_directories(P.dir, ec);
        P.assets = std::filesystem::absolute(std::filesystem::path(P.dir) / "assets", ec).lexically_normal().string();
        P.started = P.stepStarted = pipingNow();
        P.originalTheme = ui::activeTheme == ui::Theme::Light ? "light" : "dark";
        P.report["theme"] = P.originalTheme;
        P.report["theme_fixed_by_env"] = std::getenv("CHUDWARE_THEME") != nullptr;
        P.report["assets_dir"] = P.assets;
    }
    if (!P.want || P.done) return;
    ui::audit::observedItems();
    ImGuiIO& io = ImGui::GetIO();
    if (P.hold) io.AddMousePosEvent(P.holdPoint.x, P.holdPoint.y);
    if (pipingNow() - P.started > 900) {
        cscCheck("timeout", false, {{"step", P.step}, {"waiting_for", P.waiting}, {"items", cscEvidence()}});
        return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    if (!P.began) { P.began = true; P.stepStarted = pipingNow(); }
    if (pipingNow() - P.stepStarted > 120) {
        cscCheck(("step_" + std::to_string(P.step) + "_completes").c_str(), false,
                 {{"step", P.step}, {"waiting_for", P.waiting}, {"items", cscEvidence()},
                  {"windows", ui::audit::observedWindows()}});
        return;
    }
    if (!P.capture.empty()) return;
    st.activeWorkspace = AppState::Workspace::Model;
    st.showAIPanel = true;
    if (P.seeded) cscSeedSessions(st);
    if (P.settle > 0) { --P.settle; return; }
    if (ImGui::GetTime() < P.holdUntil) return;
    if (P.auditStage == 1) {
        ui::audit::AuditOptions opt; opt.regions = ui::audit::RegionAll;
        if (!ui::audit::begin(P.auditName, opt)) return;
        P.auditStage = 2; return;
    }
    if (P.auditStage == 2) {
        if (ui::audit::active()) return;
        const auto result = ui::audit::lastResult();
        P.report["audits"].push_back(result);
        nlohmann::json related = nlohmann::json::array();
        for (const char* kind : {"conflicts", "overflows"})
            for (const auto& f : result[kind]) if (cscRelated(f)) related.push_back(f);
        if (!cscCheck(P.auditName.c_str(), related.empty(), related)) return;
        P.capture = P.dir + "/" + P.auditName + ".png";
        P.auditStage = 0; return;
    }
    const float px1 = ui::metrics::px(1.0f);
    auto next = [&](int step, int settle = 4, double hold = 0.0) {
        P.step = step;
        P.settle = std::max(P.settle, settle);
        if (hold > 0.0) P.holdUntil = std::max(P.holdUntil, ImGui::GetTime() + hold);
        P.stepStarted = pipingNow();
        P.checked = false;
        P.tries = 0;
    };
    // The header view toggles (the same flags cpSetTab drives) after a header click.
    const auto onlyView = [&](bool chat, bool arts, bool sess, bool settings) {
        return st.showArtifacts == arts && st.showSessionsPicker == sess && st.showAISettingsOverlay == settings &&
               !st.showTaskList && (!chat || (!arts && !sess && !settings));
    };
    switch (P.step) {
    case 0: {
        P.waiting = "assets and synthetic transcript";
        glfwSetWindowSize(st.win, copilotShotWindowWidth(),
                          static_cast<int>(ui::metrics::px(1100.0f)));
        const bool assetsWritten = cscWriteAssets();   // fills P.files before the evidence is built
        if (!cscCheck("assets_written", assetsWritten, {{"dir", P.assets}, {"files", P.files}})) return;
        cscSeedTranscript(st);
        ui::chatLogJumpToBottom("copilot.panel");
        next(1, 12, 1.0);
        break;
    }
    case 1: {
        P.waiting = "seeded transcript";
        int tools = 0, failed = 0, thoughts = 0, markers = 0;
        bool cause = false, detail = false;
        const ChatMsg* turn = st.chat.size() == 2 ? &st.chat[1] : nullptr;
        if (turn)
            for (const ActivityItem& a : turn->activity) {
                if (a.rowKind == 3) {
                    ++tools;
                    if (a.status == "fail") {
                        ++failed;
                        cause = cause || a.detail.find("intersects the servo ear by 0.35 mm") != std::string::npos;
                    }
                }
                if (a.rowKind == 2 && a.title == "Thinking") { ++thoughts; detail = detail || !a.detail.empty(); }
                if (a.rowKind == 20) ++markers;
            }
        const nlohmann::json counts = {{"tool_rows", tools}, {"failed_rows", failed}, {"thinking_rows", thoughts},
                                       {"ask_markers", markers}, {"failure_cause_in_row", cause},
                                       {"thinking_detail", detail}, {"messages", st.chat.size()}};
        if (!cscCheck("turn_has_finished_rows_one_failed_with_cause_and_thinking_detail",
                      turn && tools >= 9 && failed == 1 && cause && thoughts == 1 && detail && markers == 1,
                      counts)) return;
        const bool answered = turn->asks.size() == 1 && turn->asks[0].status == AskStatus::Answered;
        if (!cscCheck("ask_batch_is_answered", answered && !turn->running && !turn->text.empty(),
                      {{"asks", turn->asks.size()}, {"running", turn->running}})) return;
        next(2, 4, 0.6);
        break;
    }
    case 2: {
        P.waiting = "answered question summary in view";
        if (!cscAskSummaryReady()) return;
        const nlohmann::json glyphs = cscStatusGlyphItems();
        if (!cscCheck("transcript_has_no_status_glyph_items", glyphs.empty(), glyphs)) return;
        cscAudit("01_transcript");
        next(3);
        break;
    }
    case 3:
        P.waiting = "transcript scrolled to its first row";
        if (!cscChatWheel(true)) return;
        cscAudit("01b_transcript_top");
        next(4);
        break;
    case 4: {
        P.waiting = "queued messages under a live turn";
        // A turn is live (a JobState nothing services, so the queue never drains) with two
        // messages waiting: the first carries an attachment draft.
        const double now = chatNowEpoch();
        ChatMsg user;
        user.fromUser = true;
        user.ts = now - 20.0;
        user.text = "Now round the flange edges with a 2 mm fillet and re-run the verification battery.";
        st.chat.push_back(std::move(user));
        ChatMsg live;
        live.running = true;
        live.ts = now - 15.0;
        live.liveStatus = "Running add_features";
        ::feedTurnActivity(live, "agent.tool_call", {{"id", "t-live"}, {"tool_name", "describe_part"},
                           {"target", "servo_bracket"}, {"args_preview", "{}"}, {"latency_ms", 120}, {"ok", true}});
        live.lastEventTs = now - 1.0;
        st.chat.push_back(std::move(live));
        auto run = st.activeRun();
        run->convId = st.activeConvId();
        run->docKey = st.chatDocKey;
        run->runId.clear();
        run->error.clear();
        run->errorDetail.clear();
        run->stopReason.clear();
        run->stopRequested = false;
        run->ready = false;
        run->running = true;
        st.queuedPrompts.clear();
        st.queuedPromptDrafts.clear();
        st.queuedPrompts.push_back(kCscQueued0);
        st.queuedPromptDrafts.push_back({{"attachments", nlohmann::json::array({P.files[0]})},
                                         {"inline_images", nlohmann::json::array()},
                                         {"context_refs", nlohmann::json::array()}});
        st.queuedPrompts.push_back(kCscQueued1);
        st.queuedPromptDrafts.push_back({{"attachments", nlohmann::json::array()},
                                         {"inline_images", nlohmann::json::array()},
                                         {"context_refs", nlohmann::json::array()}});
        markChatHistoryDirty();
        ui::chatLogJumpToBottom("copilot.panel");
        next(5, 10, 1.0);
        break;
    }
    case 5: {
        P.waiting = "two queued bubbles pinned inside the chat clip";
        const auto captions = cscItems("##caption", "/cp_chat_");
        if (captions.size() < 2 || !ui::chatLogAtBottom("copilot.panel")) return;
        const nlohmann::json* prompt = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", std::string()).find("##aiprompt") == 0 && item.value("visible", false)) {
                prompt = &item;
                break;
            }
        bool inside = true, clear = true;
        nlohmann::json rects = nlohmann::json::array();
        for (const auto* caption : captions) {
            inside = inside && cscInside(*caption);
            clear = clear && prompt && (*caption)["full_rect"][3].get<float>() <= (*prompt)["full_rect"][1].get<float>() + 1.0f;
            rects.push_back({{"caption", (*caption)["full_rect"]}, {"clip", (*caption)["clip"]}});
        }
        if (!cscCheck("pinned_queue_is_visible_inside_chat_clip_above_composer",
                      st.queuedPrompts.size() == 2 && ui::aiTurnActive(st) && captions.size() == 2 && inside && clear,
                      {{"queued", st.queuedPrompts.size()}, {"turn_active", ui::aiTurnActive(st)},
                       {"captions", rects}, {"composer", prompt ? (*prompt)["full_rect"] : nlohmann::json()}})) return;
        cscAudit("02_queued_stack");
        next(6, 4, 0.2);
        break;
    }
    case 6: {
        P.waiting = "hover on the first queued bubble";
        const nlohmann::json* caption = cscItem("##caption", "/cp_chat_");
        if (!caption) return;
        P.holdPoint = shotPoint(*caption);
        P.hold = true;
        next(7, 6, 0.4);
        break;
    }
    case 7:
        P.waiting = "Cancel action on the hovered queued bubble";
        if (P.input.phase == 0 && !cscItem("##cancel", "/cp_chat_")) return;
        if (cscClick("##cancel", "/cp_chat_")) next(8, 6, 0.6);
        break;
    case 8: {
        P.waiting = "cancelled message back in the composer";
        const std::string composed = ui::composerText(st);
        const bool shrank = st.queuedPrompts.size() == 1 && st.queuedPromptDrafts.size() == 1 &&
                            st.queuedPrompts[0] == kCscQueued1;
        const bool attached = std::find(st.pendingAttachments.begin(), st.pendingAttachments.end(), P.files[0]) !=
                              st.pendingAttachments.end();
        if (!cscCheck("cancel_returns_queued_text_and_attachment_to_composer_and_shrinks_queue",
                      shrank && composed == kCscQueued0 && attached,
                      {{"composer", composed}, {"queued", st.queuedPrompts}, {"attachments", st.pendingAttachments}}))
            return;
        cscAudit("03_queue_cancelled");
        next(9);
        break;
    }
    case 9: {
        P.waiting = "fake run ended";
        // Nothing may drain or launch: empty the queue and composer first, then end the run.
        st.queuedPrompts.clear();
        st.queuedPromptDrafts.clear();
        ui::composerSetText(st, std::string());
        st.pendingAttachments.clear();
        st.pendingInlineImagePaths.clear();
        st.pendingContextRefs.clear();
        if (JobState* run = st.runIfExists(st.activeConvId())) {
            run->running = false;
            run->ready = false;
        }
        if (st.chat.size() > P.seedCount)
            st.chat.erase(st.chat.begin() + static_cast<std::ptrdiff_t>(P.seedCount), st.chat.end());
        markChatHistoryDirty();
        if (!cscCheck("fake_run_ended_cleanly",
                      !ui::aiTurnActive(st) && st.queuedPrompts.empty() && ui::composerText(st).empty() &&
                          st.chat.size() == P.seedCount,
                      {{"turn_active", ui::aiTurnActive(st)}, {"messages", st.chat.size()}})) return;
        next(10, 8, 0.4);
        break;
    }
    case 10:
        P.waiting = "Artifacts header tab";
        if (cscClick("##hdr_arts")) next(11, 6, 1.8);
        break;
    case 11: {
        P.waiting = "artifact rows and tiles";
        if (!P.checked) {
            if (!cscCheck("header_artifacts_opens_its_view", onlyView(false, true, false, false),
                          {{"artifacts", st.showArtifacts}, {"sessions", st.showSessionsPicker}})) return;
            P.checked = true;
        }
        const auto rows = cscItems("##hit", "cp_artifacts");
        const auto tiles = cscItems("##tile", "cp_artifacts");
        if (rows.size() + tiles.size() < P.files.size()) return;
        std::vector<const nlohmann::json*> all(rows);
        all.insert(all.end(), tiles.begin(), tiles.end());
        bool apart = true, exist = true;
        for (size_t i = 0; i < all.size(); ++i)
            for (size_t j = i + 1; j < all.size(); ++j) apart = apart && cscApart(*all[i], *all[j]);
        for (const std::string& file : P.files) exist = exist && std::filesystem::exists(file);
        if (!cscCheck("artifacts_view_lists_every_produced_file_without_overlap",
                      apart && exist && !cscItem("Clear filters"),
                      {{"rows", rows.size()}, {"tiles", tiles.size()}, {"files", P.files},
                       {"files_exist", exist}, {"non_overlapping", apart}})) return;
        // Each produced file is exactly one row or tile: a parser that mistakes the ART blob's
        // trailing META lines for paths lists phantom files here.
        cscDeferred("artifacts_view_lists_no_rows_beyond_the_produced_files",
                    rows.size() + tiles.size() == P.files.size(),
                    {{"rows", rows.size()}, {"tiles", tiles.size()}, {"expected", P.files.size()}});
        cscAudit("04_artifacts", false, 0.6);
        next(12);
        break;
    }
    case 12:
        P.waiting = "Sessions header tab";
        P.seeded = true;
        cscSeedSessions(st);
        if (cscClick("##hdr_sess")) next(13, 6, 1.0);
        break;
    case 13: {
        P.waiting = "session rows";
        if (!P.checked) {
            if (!cscCheck("header_sessions_opens_its_view", onlyView(false, false, true, false),
                          {{"artifacts", st.showArtifacts}, {"sessions", st.showSessionsPicker}})) return;
            P.checked = true;
        }
        if (cscItems("##pick", "cp_sessions").size() < 4) return;
        nlohmann::json rows, titles;
        if (!cscCheck("session_rows_stack_without_overlap_kebabs_beside", cscSessionsGeometry(rows), rows)) return;
        if (!cscCheck("image_marker_title_renders_without_the_marker", cscSessionTitlesClean(st, titles), titles))
            return;
        cscAudit("05_sessions");
        next(14);
        break;
    }
    case 14: {
        P.waiting = "second session row";
        const nlohmann::json* row = cscItem("##pick", "cp_sessions", 1);
        if (!row) return;
        P.holdPoint = shotPoint(*row);
        P.hold = true;
        next(15, 6, 0.5);
        break;
    }
    case 15:
        P.waiting = "kebab beside the hovered row";
        if (!cscItem("##more", "cp_sessions", 1)) return;
        cscAudit("06_sessions_hover", true);
        next(16);
        break;
    case 16:
        P.waiting = "kebab of the hovered row";
        if (cscClick("##more", "cp_sessions", 1)) {
            P.holdPoint = P.input.point;
            P.hold = true;
            next(17, 6, 0.5);
        }
        break;
    case 17: {
        P.waiting = "session actions menu";
        const nlohmann::json* rename = cscItem("Rename");
        const nlohmann::json* fork = cscItem("Fork");
        const nlohmann::json* del = cscItem("Delete", nullptr, 0, true, true);
        if (!rename || !fork || !del) return;
        if (!cscCheck("kebab_menu_lists_actions_inside_its_popup",
                      cscInside(*rename) && cscInside(*fork) && cscInside(*del),
                      {{"rename", *rename}, {"fork", *fork}, {"delete", *del}})) return;
        P.popups = true;
        cscAudit("07_sessions_menu", true);
        next(18);
        break;
    }
    case 18:
        P.waiting = "Escape closes the menu";
        P.hold = false;
        if (P.input.key(ImGuiKey_Escape)) next(19, 6, 0.4);
        break;
    case 19:
        P.waiting = "menu closed, Quick settings tab";
        P.popups = false;
        if (!P.checked) {
            // The main viewport runs without ImGui keyboard navigation, which is what closes a
            // popup on Escape: record whether the menu really went away, and close it directly
            // when it did not so the rest of the tour is unaffected.
            const bool closed = !cscItem("Rename") && !cscItem("Fork");
            cscObserve("escape_closes_the_kebab_menu", closed, cscEvidence());
            if (!closed) ImGui::ClosePopupToLevel(0, true);
            P.checked = true;
            P.settle = std::max(P.settle, 6);
            break;
        }
        if (cscClick("##hdr_gear")) next(20, 6, 0.8);
        break;
    case 20: {
        P.waiting = "Model sizes card framed in the Quick settings view";
        if (!P.checked) {
            if (!cscCheck("header_settings_opens_its_view", onlyView(false, false, false, true),
                          {{"settings", st.showAISettingsOverlay}, {"sessions", st.showSessionsPicker}})) return;
            P.checked = true;
        }
        const nlohmann::json* pane = cscPane("/cp_settings_");
        const nlohmann::json* smallRow = cscItem("Small", "cp_settings", 0, false, true);
        const nlohmann::json* mediumRow = cscItem("Medium", "cp_settings", 0, false, true);
        const nlohmann::json* largeRow = cscItem("Large", "cp_settings", 0, false, true);
        if (!pane) return;
        if (!smallRow || !mediumRow || !largeRow) { cscScan("/cp_settings_"); return; }
        const float lineH = ImGui::GetTextLineHeight();
        const auto& view = (*pane)["rect"];
        const float top = (*smallRow)["full_rect"][1].get<float>(), bottom = (*largeRow)["full_rect"][3].get<float>();
        const bool atBottom = pane->value("scroll_y", 0.0f) >= pane->value("scroll_max_y", 0.0f) - 0.5f;
        const bool framed = top >= view[1].get<float>() + 3.0f * lineH && bottom <= view[3].get<float>() - 0.5f * lineH;
        const bool fits = top >= view[1].get<float>() && bottom <= view[3].get<float>();
        if (!framed && !(atBottom && fits)) {
            shotScrollTo("Small", "cp_settings", true, smallRow);
            return;
        }
        if (!cscCheck("model_sizes_rows_framed_in_quick_settings", true,
                      {{"small", *smallRow}, {"medium", *mediumRow}, {"large", *largeRow}, {"view", view}})) return;
        cscAudit("08_quick_settings");
        next(21);
        break;
    }
    case 21:
        P.waiting = "Chat header tab";
        if (cscClick("##hdr_chat")) next(22, 6, 0.8);
        break;
    case 22:
        P.waiting = "narrow window";
        if (!cscCheck("header_chat_returns_to_the_transcript", onlyView(true, false, false, false),
                      {{"settings", st.showAISettingsOverlay}, {"sessions", st.showSessionsPicker}})) return;
        P.narrowWindowW = ui::metrics::px(640.0f);
        glfwSetWindowSize(st.win, static_cast<int>(P.narrowWindowW), static_cast<int>(ui::metrics::px(1100.0f)));
        next(23, 14, 0.8);
        break;
    case 23: {
        P.waiting = "~320 px copilot column and answered summary";
        const ImGuiWindow* column = ImGui::FindWindowByName("Copilot###AI");
        const float width = column ? column->Size.x : 0.0f;
        const float target = ui::metrics::px(320.0f);
        if (!P.checked && std::fabs(width - target) > ui::metrics::px(8.0f)) {
            // The column is half the window until it reaches its own width: re-aim the window.
            if (++P.tries > 4) {
                cscCheck("copilot_column_reaches_about_320px", false,
                         {{"column", cscWindowSize(px1)}, {"window_width", P.narrowWindowW / px1}});
                return;
            }
            P.narrowWindowW = std::clamp(P.narrowWindowW + 2.0f * (target - width), ui::metrics::px(420.0f),
                                         ui::metrics::px(1280.0f));
            glfwSetWindowSize(st.win, static_cast<int>(P.narrowWindowW),
                              static_cast<int>(ui::metrics::px(1100.0f)));
            P.settle = std::max(P.settle, 14);
            P.holdUntil = std::max(P.holdUntil, ImGui::GetTime() + 0.8);
            break;
        }
        if (!P.checked) {
            if (!cscCheck("copilot_column_is_about_320px", true,
                          {{"column", cscWindowSize(px1)}, {"window_width", P.narrowWindowW / px1}})) return;
            P.checked = true;
        }
        if (!cscAskSummaryReady()) return;
        cscAudit("11_transcript_narrow");
        next(24);
        break;
    }
    case 24:
        P.waiting = "Artifacts header tab (narrow)";
        if (cscClick("##hdr_arts")) next(25, 6, 1.8);
        break;
    case 25: {
        P.waiting = "artifact rows and tiles (narrow)";
        if (!P.checked) {
            if (!cscCheck("header_artifacts_opens_its_view_narrow", onlyView(false, true, false, false),
                          {{"artifacts", st.showArtifacts}})) return;
            P.checked = true;
        }
        const auto rows = cscItems("##hit", "cp_artifacts");
        const auto tiles = cscItems("##tile", "cp_artifacts");
        if (rows.size() + tiles.size() < P.files.size()) return;
        std::vector<const nlohmann::json*> all(rows);
        all.insert(all.end(), tiles.begin(), tiles.end());
        bool apart = true;
        for (size_t i = 0; i < all.size(); ++i)
            for (size_t j = i + 1; j < all.size(); ++j) apart = apart && cscApart(*all[i], *all[j]);
        if (!cscCheck("artifacts_narrow_lists_every_file_without_overlap", apart,
                      {{"rows", rows.size()}, {"tiles", tiles.size()}, {"column", cscWindowSize(px1)}})) return;
        cscDeferred("artifacts_narrow_lists_no_rows_beyond_the_produced_files",
                    rows.size() + tiles.size() == P.files.size(),
                    {{"rows", rows.size()}, {"tiles", tiles.size()}, {"expected", P.files.size()}});
        cscAudit("14_artifacts_narrow");
        next(26);
        break;
    }
    case 26:
        P.waiting = "Sessions header tab (narrow)";
        if (cscClick("##hdr_sess")) next(27, 6, 1.0);
        break;
    case 27: {
        P.waiting = "session rows (narrow)";
        if (!P.checked) {
            if (!cscCheck("header_sessions_opens_its_view_narrow", onlyView(false, false, true, false),
                          {{"sessions", st.showSessionsPicker}})) return;
            P.checked = true;
        }
        if (cscItems("##pick", "cp_sessions").size() < 4) return;
        nlohmann::json rows, titles;
        if (!cscCheck("session_rows_narrow_stack_without_overlap", cscSessionsGeometry(rows), rows)) return;
        if (!cscCheck("image_marker_title_clean_narrow", cscSessionTitlesClean(st, titles), titles)) return;
        cscAudit("15_sessions_narrow");
        next(60);
        break;
    }
    case 60: {
        // A running editing turn shows one busy pill over the 3D view. A long label, so a narrow
        // window has to elide it instead of running it under the view toolbar.
        P.waiting = "HUD busy pill";
        // Back at the tour's own window width, so the pill has the viewport strip to work in.
        ui::resetOverlayColumns();
        glfwSetWindowSize(st.win, copilotShotWindowWidth(),
                          static_cast<int>(ui::metrics::px(1100.0f)));
        auto run = st.activeRun();
        run->isCompaction = false;
        run->convId = st.activeConvId();
        run->running = true;
        st.agentV2Running = true;
        st.livePhase = "Building the mounting flange and the servo ear clearance cut";
        st.agentV2Status = "Exporting the drawing, the STEP model and the bill of materials";
        next(61, 16, 1.0);
        break;
    }
    case 61:
        cscAudit("16_hud_status");
        next(62);
        break;
    case 62:
        st.activeRun()->running = false;
        st.agentV2Running = false;
        st.livePhase.clear();
        st.agentV2Status.clear();
        next(63, 4, 0.3);
        break;
    case 63: {
        // A spent provider allowance as the public demo reported it (2026-12-17): the stream's
        // error status carries the raw 429 body with no stop_reason, the harness stops OMP's
        // retry, and the turn result carries the same body.
        P.waiting = "provider refusal card";
        st.showSessionsPicker = false;
        const double now = chatNowEpoch();
        const std::string raw =
            "429 {\"type\":\"error\",\"error\":{\"type\":\"demo_quota_exhausted\",\"message\":"
            "\"This demo session's Claude allowance is used up; pick a free model to keep going.\"}}";
        ChatMsg user;
        user.fromUser = true;
        user.ts = now - 8.0;
        user.text = "Add a 2 mm chamfer to the top edges.";
        st.chat.push_back(std::move(user));
        ChatMsg live;
        live.running = true;
        live.ts = now - 6.0;
        live.model = "claude-sonnet-5-5";
        st.chat.push_back(std::move(live));
        auto run = st.activeRun();
        run->kind = JOB_CHAT;
        run->isCompaction = false;
        run->convId = st.activeConvId();
        run->docKey = st.chatDocKey;
        run->stopRequested = false;
        run->stopReason.clear();
        run->converged = false;
        run->errorIsCad = false;
        run->error = raw;
        run->errorDetail = raw;
        run->errorHuman.clear();
        {
            std::lock_guard<std::mutex> lk(run->evMtx);
            run->events.push_back({"orch_sub_run", "", std::make_shared<const nlohmann::json>(
                nlohmann::json{{"id", "retry-1"}, {"purpose", "Retry stopped"}, {"status", "done"}})});
            run->events.push_back({"orch_status", "", std::make_shared<const nlohmann::json>(
                nlohmann::json{{"phase", "error"}, {"error", raw}})});
        }
        st.agentV2Running = true;
        run->running = false;
        run->ready = true;
        ui::chatLogJumpToBottom("copilot.panel");
        next(64, 12, 1.0);
        break;
    }
    case 64: {
        P.waiting = "provider refusal settled";
        const ChatMsg& m = st.chat.back();
        if (m.running) return;
        const std::string sentence =
            "This demo session's Claude allowance is used up. Pick a free model to keep going.";
        if (!cscCheck("provider_refusal_reads_as_its_sentence",
                      m.errorHuman == sentence && m.errKind == ERR_SYSTEM &&
                      m.text.find("error in the app") == std::string::npos,
                      {{"human", m.errorHuman}, {"text", m.text}, {"kind", m.errKind}}))
            return;
        if (!cscCheck("provider_refusal_is_a_warning_not_a_system_error",
                      st.statusKind == 1 && st.status == "AI allowance used up",
                      {{"status", st.status}, {"kind", st.statusKind}}))
            return;
        // The raw body lives behind "Error details" only (the card itself is checked in the shot).
        if (!cscCheck("provider_refusal_keeps_the_raw_body_for_details",
                      m.errorFull.find("demo_quota_exhausted") != std::string::npos,
                      {{"full", m.errorFull}}))
            return;
        cscAudit("17_provider_refusal");
        next(65);
        break;
    }
    case 65:
        P.waiting = "Pick a model opens the picker";
        if (cscClick("Pick a model")) next(66, 8, 1.0);
        break;
    case 66: {
        // No other popup is open at this point of the tour; the shot shows it is the picker.
        const bool open = ImGui::GetCurrentContext()->OpenPopupStack.Size > 0;
        if (!cscCheck("pick_a_model_opens_the_model_picker", open)) return;
        cscAudit("17b_model_picker");
        next(67);
        break;
    }
    case 67: {
        ImGui::ClosePopupsExceptModals();
        st.chat.pop_back();
        st.chat.pop_back();
        st.status = "Ready.";
        st.statusKind = 0;
        st.checkingFiles = true;
        next(68, 4, 0.3);
        break;
    }
    case 68: {
        // A first start from a hard disk: the status bar and the composer both say why it waits.
        cscAudit("18_checking_files");
        next(69);
        break;
    }
    case 69:
        st.checkingFiles = false;
        next(28, 4, 0.3);
        break;
    case 28:
        P.waiting = "default column width restored";
        ui::resetOverlayColumns();
        glfwSetWindowSize(st.win, static_cast<int>(ui::metrics::px(1280.0f)),
                          static_cast<int>(ui::metrics::px(1100.0f)));
        next(29, 16, 1.0);
        break;
    case 29: {
        P.waiting = "light theme";
        const ImGuiWindow* column = ImGui::FindWindowByName("Copilot###AI");
        const float width = column ? column->Size.x : 0.0f;
        if (!cscCheck("default_column_width_restored", width >= ui::metrics::px(330.0f),
                      {{"column", cscWindowSize(px1)}})) return;
        P.lightPass = std::getenv("CHUDWARE_THEME") == nullptr && ui::activeTheme == ui::Theme::Dark;
        if (!P.lightPass) {
            P.report["notes"].push_back(
                "light pass skipped: the theme is fixed by CHUDWARE_THEME (or already light); run the scenario "
                "once per CHUDWARE_THEME value instead");
            next(99);
            break;
        }
        ui::applyTheme(ui::Theme::Light, st.scale);
        st.settings.theme = "light";
        next(30, 10, 1.0);
        break;
    }
    case 30: {
        P.waiting = "session rows (light)";
        if (cscItems("##pick", "cp_sessions").size() < 4) return;
        nlohmann::json rows;
        if (!cscCheck("light_theme_is_active", ui::activeTheme == ui::Theme::Light, nlohmann::json::object()))
            return;
        if (!cscCheck("session_rows_light_stack_without_overlap", cscSessionsGeometry(rows), rows)) return;
        cscAudit("21_sessions_light");
        next(31);
        break;
    }
    case 31:
        P.waiting = "Artifacts header tab (light)";
        if (cscClick("##hdr_arts")) next(32, 6, 1.8);
        break;
    case 32: {
        P.waiting = "artifact rows and tiles (light)";
        const auto rows = cscItems("##hit", "cp_artifacts");
        const auto tiles = cscItems("##tile", "cp_artifacts");
        if (rows.size() + tiles.size() < P.files.size()) return;
        cscAudit("24_artifacts_light");
        next(33);
        break;
    }
    case 33:
        P.waiting = "Chat header tab (light)";
        if (cscClick("##hdr_chat")) next(34, 6, 0.8);
        break;
    case 34:
        P.waiting = "answered summary in view (light)";
        if (!cscAskSummaryReady()) return;
        cscAudit("22_transcript_light");
        next(35);
        break;
    case 35:
        P.waiting = "dark theme restored";
        ui::applyTheme(ui::Theme::Dark, st.scale);
        st.settings.theme = P.originalTheme;
        next(99, 8, 0.6);
        break;
    case 99:
        if (P.deferred.empty()) P.report["ok"] = true;
        else P.report["failure"] = P.deferred;
        P.failed = !P.deferred.empty();
        P.done = true;
        P.capture = P.dir + "/final.png";
        break;
    }
}

bool copilotShowcaseEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& P = g_csc;
    if (!P.want) return false;
    ++st.frame;
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
        P.dirty = true;
    }
    bool wrote = true;
    if (P.dirty || P.done) {
        std::ofstream out(P.dir + "/report.json", std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.flush();
        wrote = static_cast<bool>(out);
        P.dirty = false;
    }
    swapScenarioFrame(st.win);
    done = P.done;
    if (!wrote || (done && P.failed)) {
        core::framestats::flushReport();
        std::fflush(nullptr);
        std::_Exit(EXIT_FAILURE);
    }
    return true;
}

}  // namespace scenario_detail
