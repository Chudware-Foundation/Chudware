// CHUDWARE_SHOT=memsoak — see memsoak_scenario.h.
#include "memsoak_scenario.h"

#include <GLFW/glfw3.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include "stb_image_write.h"

#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "anim.h"
#include "copilot/copilot_internal.h"
#include "feature_tree.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace ui {
namespace {

struct ProcMem {
    double privateMb = 0;   // commit charge (Windows) / anonymous, shared and swapped pages (elsewhere)
    double workingSetMb = 0;
    double liveMb = 0;      // glibc: bytes handed out by malloc and not freed
};

ProcMem sampleProcessMemory() {
    ProcMem m;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        m.privateMb = pmc.PrivateUsage / 1048576.0;
        m.workingSetMb = pmc.WorkingSetSize / 1048576.0;
    }
#else
    std::ifstream status("/proc/self/status");
    std::string key;
    while (status >> key) {
        double kb = 0;
        if (key == "VmRSS:" && status >> kb) m.workingSetMb = kb / 1024.0;
        else if ((key == "RssAnon:" || key == "RssShmem:" || key == "VmSwap:") && status >> kb)
            m.privateMb += kb / 1024.0;
        status.ignore(4096, '\n');
    }
#endif
#ifdef __GLIBC__
    const auto heap = mallinfo2();
    m.liveMb = (heap.uordblks + heap.hblkhd) / 1048576.0;
#endif
    return m;
}

// Bytes the transcripts themselves hold (text + activity strings), to compare against growth.
double transcriptMb(const AppState& st) {
    size_t bytes = 0;
    auto add = [&](const std::vector<ChatMsg>& msgs) {
        for (const auto& m : msgs) {
            bytes += m.text.size() + m.errorFull.size();
            for (const auto& a : m.activity)
                bytes += a.detail.size() + a.title.size() + a.reason.size() + a.stage.size();
        }
    };
    add(st.chat);
    for (const auto& c : st.conversations) add(c.msgs);
    return bytes / 1048576.0;
}

struct Soak {
    bool init = false, want = false, done = false, failed = false;
    bool docs = true, chat = true, images = true;
    int iters = 40, convEvery = 5;
    int iter = 0, step = 0, settle = 0, waitFrames = 0;
    std::vector<std::string> files;   // CHUDWARE_MEMSOAK_FILES: measure these instead of the loop
    std::string dir;
    nlohmann::json report;
    std::chrono::steady_clock::time_point started;
};
Soak g_soak;

void soakFail(const std::string& why) {
    g_soak.failed = true;
    g_soak.done = true;
    g_soak.report["error"] = why;
    std::fprintf(stderr, "memsoak: FAILED %s\n", why.c_str());
}

// A distinct noisy RGBA image per (iteration, slot), so every decode is a cache miss.
std::string writeSoakPng(const std::string& dir, int iter, int slot) {
    const int w = 1280, h = 960;
    std::vector<unsigned char> px((size_t)w * h * 4);
    uint32_t s = 0x9e3779b9u ^ (uint32_t)(iter * 131 + slot * 7919);
    for (size_t i = 0; i < px.size(); i += 4) {
        s ^= s << 13; s ^= s >> 17; s ^= s << 5;
        px[i] = (unsigned char)(s & 0xff);
        px[i + 1] = (unsigned char)((s >> 8) & 0xff);
        px[i + 2] = (unsigned char)((i / 4 % w) * 255 / w);
        px[i + 3] = 255;
    }
    char name[64];
    std::snprintf(name, sizeof(name), "/img_%03d_%d.png", iter, slot);
    const std::string path = dir + name;
    stbi_write_png(path.c_str(), w, h, 4, px.data(), w * 4);
    return path;
}

// One synthetic agent turn through the real append + event-fold seams.
void appendSoakTurn(AppState& st, int iter) {
    ChatMsg user;
    user.fromUser = true;
    user.text = "Iteration " + std::to_string(iter) + ": tighten the bracket.";
    if (g_soak.images) {
        user.text += " [Image #1] [Image #2]";
        user.imagePaths = {writeSoakPng(g_soak.dir, iter, 0), writeSoakPng(g_soak.dir, iter, 1)};
    }
    st.chat.push_back(std::move(user));
    appendChatRawMessage(st, st.chat.back());

    ChatMsg turn;
    turn.running = true;
    turn.model = "soak-model";
    st.chat.push_back(std::move(turn));
    appendChatRawMessage(st, st.chat.back());

    const std::string prose(160, 'x');
    for (int d = 0; d < 40; ++d)
        ::feedTurnActivity(st.chat.back(), "assistant_delta",
                           {{"channel", d < 20 ? "thinking" : "text"}, {"text", prose + " "}});
    const std::string args(4096, 'a');
    for (int t = 0; t < 10; ++t) {
        nlohmann::json ev = {{"id", "call-" + std::to_string(iter) + "-" + std::to_string(t)},
                             {"tool_name", "render_part"}, {"target", "bracket"},
                             {"args_preview", "{\"view\": \"iso\", \"pad\": \"" + args + "\"}"},
                             {"latency_ms", 140}, {"ok", true}};
        if (t < 2 && g_soak.images)
            ev["artifacts"] = nlohmann::json::array(
                {{{"path", st.chat[st.chat.size() - 2].imagePaths[(size_t)t]}, {"kind", "image"}}});
        ::feedTurnActivity(st.chat.back(), "agent.tool_call", ev);
    }
    ChatMsg& done = st.chat.back();
    done.text = "Done with iteration " + std::to_string(iter) + ".";
    done.running = false;
    ::feedTurnActivity(done, "run_finished", {{"status", "ok"}});
    markChatHistoryDirty();
}

void sample(AppState& st, const char* phase) {
    const ProcMem m = sampleProcessMemory();
    size_t msgs = st.chat.size();
    for (const auto& c : st.conversations) msgs += c.msgs.size();
    g_soak.report["samples"].push_back({
        {"iter", g_soak.iter}, {"phase", phase},
        {"private_mb", m.privateMb}, {"working_set_mb", m.workingSetMb}, {"live_mb", m.liveMb},
        {"transcript_mb", transcriptMb(st)}, {"messages", msgs},
        {"conversations", st.conversations.size()}, {"doc_tabs", st.docTabs.size()},
        {"retired_sessions", st.retiredSessions.size()},
        {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                  g_soak.started).count()}});
    std::printf("memsoak: iter=%d %s private=%.1fMB ws=%.1fMB live=%.1fMB transcript=%.2fMB msgs=%zu\n",
                g_soak.iter, phase, m.privateMb, m.workingSetMb, m.liveMb, transcriptMb(st), msgs);
    std::fflush(stdout);
}

// Least-squares slope of private MB over iterations [from, end) for one phase tag.
double slopeMbPerIter(const nlohmann::json& samples, int from) {
    double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (const auto& s : samples) {
        if (s["iter"].get<int>() < from || s["phase"] != "settled") continue;
        const double x = s["iter"].get<int>(), y = s["private_mb"].get<double>();
        n += 1; sx += x; sy += y; sxx += x * x; sxy += x * y;
    }
    if (n < 2 || n * sxx - sx * sx == 0) return 0;
    return (n * sxy - sx * sy) / (n * sxx - sx * sx);
}

// CHUDWARE_MEMSOAK_FILES: open each file in its own tab the way Recent does, save the chats, visit
// every tab once more, close them all. One sample after each of these, each taken two seconds after
// the app has settled.
void filesTick(AppState& st) {
    Soak& s = g_soak;
    ui::anim::requestFrames();
    static std::chrono::steady_clock::time_point quiet;
    const int files = (int)s.files.size();
    const bool opening = s.iter > 0 && s.iter <= files;
    const auto tabOf = [&](const std::string& path) {
        for (int i = 0; i < (int)st.docTabs.size(); ++i)
            if (st.docTabs[i].path == path) return i;
        return -1;
    };
    const auto now = std::chrono::steady_clock::now();
    if (!st.requestOpenPath.empty() || st.rebuildsInFlight || st.rpc.interactionBusy() ||
        !featureTreeOpenProgress().empty() || (opening && tabOf(s.files[s.iter - 1]) < 0)) {
        quiet = now;
        if (opening && ++s.waitFrames > 40000) soakFail("did not open " + s.files[s.iter - 1]);
        return;
    }
    // Closed documents are freed, and the heap trimmed (core/heap_trim.h), a little later.
    if (std::chrono::duration<double>(now - quiet).count() < (s.iter == files + 3 ? 5.0 : 2.0)) return;
    quiet = now;
    s.waitFrames = 0;
    if (s.iter == 0) sample(st, "empty");
    else if (opening) sample(st, ("open " + std::filesystem::path(s.files[s.iter - 1]).filename().string()).c_str());
    else if (s.iter == files + 1) sample(st, "chats saved");
    else if (s.step < (int)st.docTabs.size() && s.iter == files + 2) {
        st.switchToTab(s.step++);   // stays in this iteration until every tab was on screen
        return;
    } else if (s.iter == files + 2) sample(st, "tabs visited");
    else if (s.iter == files + 3) sample(st, "closed");
    else {
#ifdef __GLIBC__
        malloc_trim(0);
        sample(st, "trimmed");
#endif
        s.report["ok"] = true;
        s.done = true;
        return;
    }
    ++s.iter;
    if (s.iter <= files) st.requestOpenPath = s.files[s.iter - 1];
    else if (s.iter == files + 1) markChatHistoryDirty();
    else if (s.iter == files + 3)
        while (!st.docTabs.empty()) st.closeDocTab((int)st.docTabs.size() - 1);
}

}  // namespace

void memSoakTick(AppState& st) {
    Soak& s = g_soak;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "memsoak") == 0;
        if (!s.want) return;
        if (const char* v = std::getenv("CHUDWARE_MEMSOAK_ITERS")) s.iters = std::max(2, std::atoi(v));
        if (const char* v = std::getenv("CHUDWARE_MEMSOAK_CONV_EVERY")) s.convEvery = std::max(1, std::atoi(v));
        if (const char* v = std::getenv("CHUDWARE_MEMSOAK_PHASES")) {
            const std::string phases = v;
            s.docs = phases.find("docs") != std::string::npos;
            s.chat = phases.find("chat") != std::string::npos;
            s.images = phases.find("noimg") == std::string::npos;
        }
        if (const char* v = std::getenv("CHUDWARE_MEMSOAK_FILES")) {
            std::stringstream list(v);
            for (std::string file; std::getline(list, file, '|');)
                if (!file.empty()) s.files.push_back(file);
        }
        const char* out = std::getenv("CHUDWARE_MEMSOAK_OUT");
        const char* repo = std::getenv("CHUDWARE_REPO");
        s.dir = out && *out ? std::string(out) : std::string(repo ? repo : ".") + "/scratch/memsoak";
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        s.report = {{"scenario", "memsoak"}, {"ok", false}, {"iters", s.iters},
                    {"docs", s.docs}, {"chat", s.chat}, {"images", s.images},
                    {"conv_every", s.convEvery},
                    {"samples", nlohmann::json::array()}};
        s.started = std::chrono::steady_clock::now();
        st.showAIPanel = true;
        if (ec) soakFail("cannot create " + s.dir + ": " + ec.message());
    }
    if (!s.want || s.done) return;
    if (!st.workerStarted || st.frame < 5) return;
    if (std::getenv("CHUDWARE_MEMSOAK_FILES")) { filesTick(st); return; }
    if (s.settle > 0) { --s.settle; return; }
    // Background metadata polls (model catalog, usage) may stay in flight; only document work
    // has to settle between steps.
    if (st.rpc.interactionBusy()) {
        if (++s.waitFrames % 600 == 0)
            std::printf("memsoak: iter=%d step=%d waiting on interaction RPCs (%d frames)\n",
                        s.iter, s.step, s.waitFrames);
        return;
    }
    s.waitFrames = 0;
    std::printf("memsoak: iter=%d step=%d\n", s.iter, s.step);
    std::fflush(stdout);

    if (s.iter == 0 && s.step == 0 && s.report["samples"].empty()) sample(st, "baseline");
    std::string err;
    switch (s.step) {
        case 0:  // open a part and model it
            if (s.docs) {
                if (!st.docMirror.newPart(st.worker, err)) { soakFail("new_part: " + err); return; }
                st.clearViewportForNewDoc();
                st.addDocTab(false);
                const double k = 1.0 + (s.iter % 7) * 0.1;
                const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
                    {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Soak block"},
                        {"params", {{"length", 60.0 * k}, {"width", 40.0}, {"height", 12.0}}},
                        {"centered", true}}}},
                    {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "Soak boss"},
                        {"params", {{"radius", 9.0 * k}, {"height", 30.0}, {"centered", true}}}}}}}));
                if (!r.ok || r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)) {
                    soakFail("model: " + r.error_message + " " + err);
                    return;
                }
            }
            s.step = 1;
            s.settle = 4;
            return;
        case 1:  // chat traffic, rendered for a few frames so thumbnails decode
            if (s.chat) {
                if (s.iter > 0 && s.iter % s.convEvery == 0) newConversation(st);
                appendSoakTurn(st, s.iter);
            }
            s.step = 2;
            s.settle = 6;
            return;
        case 2:  // close the part
            if (s.docs && st.activeTab >= 0) st.closeDocTab(st.activeTab);
            s.step = 3;
            s.settle = 6;
            return;
        default:
            sample(st, "settled");
            s.step = 0;
            if (++s.iter >= s.iters) {
                const auto& samples = s.report["samples"];
                s.report["slope_private_mb_per_iter_second_half"] = slopeMbPerIter(samples, s.iters / 2);
                s.report["ok"] = true;
                s.done = true;
            }
            return;
    }
}

bool memSoakEndFrame(AppState& st, bool& breakLoop) {
    Soak& s = g_soak;
    if (!s.want) return false;
    ++st.frame;
    glfwSwapBuffers(st.win);
    if (s.done) {
        flushChatPersistence(st);
        sample(st, "final");
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << s.report.dump(2) << '\n';
        out.close();
        std::printf("memsoak: report -> %s/report.json ok=%d slope=%.3f MB/iter\n", s.dir.c_str(),
                    (int)!s.failed,
                    s.report.value("slope_private_mb_per_iter_second_half", 0.0));
        std::fflush(stdout);
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

}  // namespace ui
