// CHUDWARE_SHOT=docstall — see docstall_scenario.h.
#include "docstall_scenario.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#include "../core/app_state.h"
#include "../core/engine_events.h"
#include "../core/frame_stats.h"
#include "anim.h"
#include "ecad/ecad_mirror.h"
#include "ecad/ecad_panel.h"
#include "feature_tree.h"

namespace ui {
namespace {

namespace FS = core::framestats;
using Clock = std::chrono::steady_clock;

enum Step {
    Build, Save, OpenFirst, OpenFirstWait, History, HistoryDone, Undo, Redo, Rapid, RapidWait,
    OpenSecond, OpenThird, OpenThirdWait, TabBack, TabBackWait, OpenFourth, CloseFourth,
    CloseWait, BoardOpen, BoardStarted, BoardWait, BoardAway, BoardBack, Finish
};

// The rapid burst: undo x3, redo, undo, redo x2. Never runs past either end of the history and
// leaves the document one step short of its full history.
constexpr bool kBurstRedo[] = {false, false, false, true, false, true, true};
constexpr int kBurst = static_cast<int>(sizeof(kBurstRedo) / sizeof(kBurstRedo[0]));

struct Stall {
    bool init = false, want = false, done = false, failed = false;
    bool gate = false;      // wait for the document to settle before the next step acts
    int step = Build;
    int holes = 10, depth = 6;
    int count = 0;          // progress inside the current step
    int idle = 0;           // consecutive settled frames
    int key = 0;            // 0 = press next, 1 = release next, 2 = waiting for the result
    int waited = 0, retries = 0;
    int baseRevision = -1;  // revision when the current step was requested
    int fullFeatures = 0;   // feature count with the whole history applied
    double settleMs = 0;    // request -> first settled frame of the current step
    std::string dir, files[4], docs[4], board;
    int boardLoads = 0;     // times the editor read the board before the tab switch
    const char* phase = "setup";
    nlohmann::json report;
    Clock::time_point started, lastTick, requested;
};
Stall g;

double msSince(Clock::time_point t) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t).count();
}

void fail(const std::string& why) {
    g.failed = g.done = true;
    g.report["error"] = "step " + std::to_string(g.step) + ": " + why;
    std::fprintf(stderr, "docstall: FAILED step=%d: %s\n", g.step, why.c_str());
    FS::setPhase("failed");
}

void enter(const char* phase, int step, bool gate = true) {
    g.phase = phase;
    FS::setPhase(phase);
    g.step = step;
    g.count = g.key = g.idle = g.waited = 0;
    g.gate = gate;
    std::printf("docstall: %s\n", phase);
    std::fflush(stdout);
}

void swapFrame(GLFWwindow* win) {
    FS::Scope timing("swap");
    glfwSwapBuffers(win);
    FS::markSwap(timing.elapsedMs());
}

int featureCount(const AppState& st) {
    const auto& tree = st.docMirror.tree();
    const auto it = tree.find("features");
    return it != tree.end() && it->is_array() ? static_cast<int>(it->size()) : 0;
}

int tabForPath(const AppState& st, const std::string& path) {
    for (int i = 0; i < static_cast<int>(st.docTabs.size()); ++i)
        if (st.docTabs[i].path == path) return i;
    return -1;
}

// No document work is queued or in flight, and the mesh on screen is the active document's
// current revision.
bool settled(const AppState& st) {
    return st.requestOpenPath.empty() && st.rebuildsInFlight == 0 && !st.rpc.interactionBusy() &&
           st.isActiveMirrorDoc() && st.hasDocMesh &&
           st.committedMeshDocId == st.docMirror.docId() &&
           st.committedMeshRevision == st.docMirror.revision();
}

// True once settled() has held for a few presented frames. settleMs is taken on the first.
bool settledFor(const AppState& st) {
    if (!settled(st)) {
        g.idle = 0;
        return false;
    }
    if (g.idle++ == 0) g.settleMs = msSince(g.requested);
    return g.idle >= 8;
}

bool applyAndLoad(AppState& st, const nlohmann::json& ops) {
    const auto r = st.docMirror.applyOps(st.worker, ops);
    std::string err;
    if (!r.ok || r.aicm_path.empty() || !st.loadDocMesh(r.aicm_path, err)) {
        fail("apply: " + r.error_message + (err.empty() ? "" : " " + err));
        return false;
    }
    return true;
}

constexpr int kBoardTracks = 4000;   // enough that reading it takes many frames

// A KiCad board on disk, written by the engine and closed again.
bool saveBoard(AppState& st) {
    nlohmann::json made, res;
    std::string err;
    nlohmann::json ops = nlohmann::json::array();
    for (int i = 0; i < kBoardTracks; ++i) {
        const double x = 5.0 + i % 100, y = 5.0 + 10.0 * (i / 100);
        ops.push_back({{"op", "pcb_add_track"}, {"layer", "F.Cu"}, {"width", 0.25},
                       {"p1", {x, y}}, {"p2", {x, y + 5.0}}});
    }
    const auto call = [&](const char* method, const nlohmann::json& params, nlohmann::json& out) {
        if (st.worker.call(method, params, out, err, 60000) &&
            !(out.is_object() && out.contains("code")))
            return true;
        fail(std::string(method) + ": " + (err.empty() ? out.dump() : err));
        return false;
    };
    std::error_code ec;   // the files of an earlier run: saving refuses to replace them
    for (const char* ext : {".kicad_pcb", ".kicad_pro"})
        std::filesystem::remove(std::filesystem::u8path(g.board).replace_extension(ext), ec);
    if (!call("ecad_new", {{"kind", "pcb"}, {"name", "docstall"}}, made)) return false;
    const auto id = made.value("doc_id", std::string());
    return call("ecad_apply_ops", {{"doc_id", id}, {"base_revision", made.value("revision", 0)},
                                   {"ops", ops}}, res) &&
           call("ecad_save", {{"doc_id", id}, {"path", g.board}}, res) &&
           call("ecad_close", {{"doc_id", id}}, res);
}

// Ctrl+<key> over two frames (down, then up), the way a keyboard delivers it. True on release.
bool pressCtrl(ImGuiKey key) {
    ImGuiIO& io = ImGui::GetIO();
    if (g.key == 0) {
        io.AddKeyEvent(ImGuiMod_Ctrl, true);
        io.AddKeyEvent(key, true);
        g.key = 1;
        return false;
    }
    io.AddKeyEvent(key, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    g.key = 0;
    return true;
}

// One undo (or redo) per call sequence, each waited out until its mesh is on screen and checked.
// True once `depth` of them are done.
bool historySteps(AppState& st, bool redo) {
    const ImGuiKey key = redo ? ImGuiKey_Y : ImGuiKey_Z;
    if (g.key == 0) {
        g.baseRevision = st.docMirror.revision();
        g.requested = Clock::now();
        g.idle = g.waited = 0;
        pressCtrl(key);
        return false;
    }
    if (g.key == 1) {
        pressCtrl(key);
        g.key = 2;
        return false;
    }
    if (st.docMirror.revision() == g.baseRevision) {
        // A press the window never delivered (focus change mid-run) is repeated.
        if (st.rebuildsInFlight == 0 && !st.rpc.interactionBusy() && ++g.waited > 120) {
            if (++g.retries > 5) fail("the key press never reached the undo handler");
            g.key = 0;
        }
        return false;
    }
    if (!settledFor(st)) return false;
    const int features = redo ? g.fullFeatures - g.depth + g.count + 1
                              : g.fullFeatures - g.count - 1;
    if (st.docMirror.revision() != g.baseRevision + 1 || featureCount(st) != features) {
        fail(std::string(redo ? "redo " : "undo ") + std::to_string(g.count + 1) + ": revision " +
             std::to_string(st.docMirror.revision()) + " (from " + std::to_string(g.baseRevision) +
             "), " + std::to_string(featureCount(st)) + " features, expected " +
             std::to_string(features));
        return false;
    }
    g.report[redo ? "redo_settle_ms" : "undo_settle_ms"].push_back(g.settleMs);
    g.key = 0;
    return ++g.count >= g.depth;
}

}  // namespace

void docStallTick(AppState& st) {
    if (!g.init) {
        g.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        g.want = st.shot && mode && std::strcmp(mode, "docstall") == 0;
        if (!g.want) return;
        if (const char* v = std::getenv("CHUDWARE_DOCSTALL_HOLES")) g.holes = std::max(2, std::atoi(v));
        if (const char* v = std::getenv("CHUDWARE_DOCSTALL_STEPS")) g.depth = std::max(4, std::atoi(v));
        g.holes += g.holes % 2;   // even grid: the plate centre stays solid for the added bosses
        const char* out = std::getenv("CHUDWARE_DOCSTALL_OUT");
        const char* repo = std::getenv("CHUDWARE_REPO");
        g.dir = out && *out ? std::string(out) : std::string(repo ? repo : ".") + "/scratch/docstall";
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::u8path(g.dir), ec);
        for (int i = 0; i < 4; ++i)
            g.files[i] = g.dir + "/docstall_" + static_cast<char>('a' + i) + ".step+";
        g.board = g.dir + "/docstall_board.kicad_pcb";
        g.report = {{"scenario", "docstall"}, {"ok", false}, {"holes", g.holes * g.holes},
                    {"history_steps", g.depth}, {"phases", nlohmann::json::object()}};
        g.started = Clock::now();
        FS::setPhase("setup");
        st.showFeatureTree = true;
        st.activeWorkspace = AppState::Workspace::Model;
        st.shotWorkspacePin = static_cast<int>(AppState::Workspace::Model);
        if (ec) fail("cannot create " + g.dir + ": " + ec.message());
    }
    if (!g.want || g.done) return;
    ui::anim::requestFrames();

    // Longest presented-frame interval per phase: what a user would have seen as a hitch.
    const auto now = Clock::now();
    if (g.lastTick != Clock::time_point{}) {
        auto& p = g.report["phases"][g.phase];
        if (!p.is_object()) p = {{"frames", 0}, {"max_frame_ms", 0.0}};
        p["frames"] = p["frames"].get<int>() + 1;
        p["max_frame_ms"] = std::max(
            p["max_frame_ms"].get<double>(),
            std::chrono::duration<double, std::milli>(now - g.lastTick).count());
    }
    g.lastTick = now;

    if (msSince(g.started) > 900000.0) {
        fail("timed out");
        return;
    }
    if (!st.workerStarted || st.frame < 5) return;
    if (g.gate) {
        if (!settledFor(st)) return;
        g.gate = false;
        g.idle = 0;
    }

    auto dim = [](double value) { return nlohmann::json{{"value", value}, {"expr", nullptr}}; };
    switch (g.step) {
    case Build: {
        std::string err;
        if (!st.docMirror.newPart(st.worker, err)) { fail("new part: " + err); return; }
        st.clearViewportForNewDoc();
        st.addDocTab(/*isAssembly=*/false);
        const double pitch = 10.0, side = g.holes * pitch + 10.0;
        nlohmann::json positions = nlohmann::json::array();
        for (int y = 0; y < g.holes; ++y)
            for (int x = 0; x < g.holes; ++x)
                positions.push_back({(x - (g.holes - 1) * 0.5) * pitch,
                                     (y - (g.holes - 1) * 0.5) * pitch});
        if (!applyAndLoad(st, nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Plate"}, {"params", {
                    {"length", dim(side)}, {"width", dim(side)}, {"height", dim(8)},
                    {"centered", true}}}}}}})))
            return;
        if (!applyAndLoad(st, nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
                {"type", "hole"}, {"name", "Hole grid"}, {"params", {
                    {"style", "simple"}, {"standard", "custom"}, {"diameter", dim(5)},
                    {"end", "through_all"}, {"positions", positions}}},
                {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}}})))
            return;
        g.step = Save;
        return;
    }
    case Save: {
        nlohmann::json saved;
        std::string err;
        if (!st.worker.call("doc_save", {{"doc_id", st.docMirror.docId()}, {"path", g.files[0]}},
                            saved, err, 60000) ||
            (saved.is_object() && saved.contains("code"))) {
            fail("save: " + (err.empty() ? saved.dump() : err));
            return;
        }
        std::error_code ec;
        for (int i = 1; i < 4 && !ec; ++i)
            std::filesystem::copy_file(std::filesystem::u8path(g.files[0]),
                                       std::filesystem::u8path(g.files[i]),
                                       std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) { fail("copy: " + ec.message()); return; }
        st.closeDocTab(st.activeTab);
        g.step = OpenFirst;
        return;
    }
    case OpenFirst:
        if (st.rpc.interactionBusy()) return;   // the close has to land first
        enter("open", OpenFirstWait);
        g.gate = false;
        g.requested = Clock::now();
        if (!ui::featureTreeOpenPath(st, g.files[0])) fail("open did not start");
        return;
    case OpenFirstWait: {
        const int tab = tabForPath(st, g.files[0]);
        if (tab < 0 || tab != st.activeTab || !settledFor(st)) return;
        g.docs[0] = st.docMirror.docId();
        g.report["open_settle_ms"] = g.settleMs;
        if (featureCount(st) != 2) { fail("the reopened plate lost features"); return; }
        enter("history_setup", History);
        return;
    }
    case History:
        if (!applyAndLoad(st, nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
                {"type", "cylinder"}, {"name", "Boss " + std::to_string(g.count + 1)},
                {"params", {{"radius", 2.0}, {"height", 20.0 + 2.0 * g.count},
                            {"centered", true}}}}}}})))
            return;
        if (++g.count < g.depth) return;
        g.fullFeatures = featureCount(st);
        if (g.fullFeatures != 2 + g.depth) { fail("history setup lost features"); return; }
        g.step = HistoryDone;   // the blocking add above stays in this phase's frame
        return;
    case HistoryDone:
        enter("undo", Undo);
        return;
    case Undo:
        if (historySteps(st, false)) enter("redo", Redo);
        return;
    case Redo:
        if (historySteps(st, true)) enter("rapid", Rapid);
        return;
    case Rapid:
        if (g.count == 0 && g.key == 0) {
            g.baseRevision = st.docMirror.revision();
            g.requested = Clock::now();
        }
        if (pressCtrl(kBurstRedo[g.count] ? ImGuiKey_Y : ImGuiKey_Z) && ++g.count == kBurst) {
            g.step = RapidWait;
            g.idle = g.waited = 0;
        }
        return;
    case RapidWait:
        if (st.docMirror.revision() < g.baseRevision + kBurst) {
            if (st.rebuildsInFlight == 0 && !st.rpc.interactionBusy() && ++g.waited > 300)
                fail("the burst stopped at revision " + std::to_string(st.docMirror.revision()) +
                     ", expected " + std::to_string(g.baseRevision + kBurst));
            return;
        }
        if (!settledFor(st)) return;
        if (st.docMirror.revision() != g.baseRevision + kBurst ||
            featureCount(st) != g.fullFeatures - 1) {
            fail("the burst ended at revision " + std::to_string(st.docMirror.revision()) +
                 " with " + std::to_string(featureCount(st)) + " features, expected revision " +
                 std::to_string(g.baseRevision + kBurst) + " and " +
                 std::to_string(g.fullFeatures - 1));
            return;
        }
        g.report["rapid_settle_ms"] = g.settleMs;
        enter("open_second", OpenSecond);
        return;
    case OpenSecond:
        g.requested = Clock::now();
        if (!ui::featureTreeOpenPath(st, g.files[1])) { fail("second open did not start"); return; }
        g.step = OpenThird;
        return;
    case OpenThird: {
        // The moment the second file's tab exists, open a third: on a build that loads the
        // mesh off-thread this lands while that mesh is still parsing.
        const int tab = tabForPath(st, g.files[1]);
        if (tab < 0) return;
        g.docs[1] = st.docTabs[tab].docId;
        g.report["third_opened_while_mesh_loading"] =
            core::docMeshLoading(g.docs[1], st.docMirror.revision());
        if (!ui::featureTreeOpenPath(st, g.files[2])) { fail("third open did not start"); return; }
        g.step = OpenThirdWait;
        g.idle = 0;
        return;
    }
    case OpenThirdWait: {
        const int tab = tabForPath(st, g.files[2]);
        if (tab < 0 || tab != st.activeTab || !settledFor(st)) return;
        g.docs[2] = st.docMirror.docId();
        if (g.docs[0].empty() || g.docs[1].empty() || g.docs[0] == g.docs[1] ||
            g.docs[1] == g.docs[2] || g.docs[0] == g.docs[2] || tabForPath(st, g.files[0]) < 0 ||
            tabForPath(st, g.files[1]) < 0) {
            fail("the three opened files are not three tabs");
            return;
        }
        if (featureCount(st) != 2) { fail("the third file shows the wrong tree"); return; }
        g.report["open_second_settle_ms"] = g.settleMs;
        enter("tab_back", TabBack);
        return;
    }
    case TabBack:
        g.requested = Clock::now();
        st.switchToTab(tabForPath(st, g.files[1]));
        g.step = TabBackWait;
        g.idle = 0;
        return;
    case TabBackWait:
        if (st.docMirror.docId() != g.docs[1] || !settledFor(st)) return;
        if (featureCount(st) != 2) { fail("the second file shows the wrong tree"); return; }
        g.report["tab_back_settle_ms"] = g.settleMs;
        enter("close_in_flight", OpenFourth);
        return;
    case OpenFourth:
        g.requested = Clock::now();
        if (!ui::featureTreeOpenPath(st, g.files[3])) { fail("fourth open did not start"); return; }
        g.step = CloseFourth;
        return;
    case CloseFourth: {
        const int tab = tabForPath(st, g.files[3]);
        if (tab < 0) return;
        g.docs[3] = st.docTabs[tab].docId;
        g.report["closed_while_mesh_loading"] =
            core::docMeshLoading(g.docs[3], st.docMirror.revision());
        st.closeDocTab(tab);
        g.step = CloseWait;
        g.idle = 0;
        return;
    }
    case CloseWait:
        if (!settledFor(st)) return;
        if (tabForPath(st, g.files[3]) >= 0 || st.docMirror.docId() != g.docs[1] ||
            st.committedMeshDocId != g.docs[1] || featureCount(st) != 2) {
            fail("closing the fourth tab did not return to the second file (mirror " +
                 st.docMirror.docId() + ", mesh " + st.committedMeshDocId + ")");
            return;
        }
        g.report["close_settle_ms"] = g.settleMs;
        if (!saveBoard(st)) return;
        enter("open_board", BoardOpen);
        return;
    case BoardOpen:
        g.requested = Clock::now();
        st.requestOpenPath = g.board;
        g.step = BoardStarted;
        return;
    case BoardStarted:
        // The app runs on while the engine reads the file.
        if (!st.requestOpenPath.empty()) return;
        if (tabForPath(st, g.board) >= 0 || ui::featureTreeOpenProgress().empty()) {
            fail("the board did not open in the background");
            return;
        }
        st.requestOpenPath = g.board;   // an impatient second click
        g.step = BoardWait;
        return;
    case BoardWait: {
        const int tab = tabForPath(st, g.board);
        if (tab < 0) return;
        const auto& editor = ui::ecadEditorMirror();
        if (tab != st.activeTab || static_cast<int>(editor.tracks().size()) != kBoardTracks ||
            !ui::featureTreeOpenProgress().empty()) {
            fail("the opened board is not on screen");
            return;
        }
        if (g.waited++ == 0) g.report["open_board_ms"] = msSince(g.requested);
        if (g.waited < 30 || st.rpc.busy()) return;
        if (std::count_if(st.docTabs.begin(), st.docTabs.end(),
                          [](const auto& t) { return t.path == g.board; }) != 1) {
            fail("the board opened twice");
            return;
        }
        g.boardLoads = editor.loads();
        st.switchToTab(tabForPath(st, g.files[1]));
        enter("board_away", BoardAway);
        return;
    }
    case BoardAway:
        enter("board_back", BoardBack, /*gate=*/false);
        st.switchToTab(tabForPath(st, g.board));
        return;
    case BoardBack:
        if (++g.waited < 30 || st.rpc.busy()) return;
        if (ui::ecadEditorMirror().loads() != g.boardLoads) {
            fail("switching back to the board read it again");
            return;
        }
        g.step = Finish;
        return;
    default:
        FS::setPhase("final");
        g.done = true;
        return;
    }
}

bool docStallEndFrame(AppState& st, bool& breakLoop) {
    if (!g.want) return false;
    ++st.frame;
    swapFrame(st.win);
    if (g.done) {
        g.report["ok"] = !g.failed;
        g.report["key_retries"] = g.retries;
        g.report["seconds"] = msSince(g.started) / 1000.0;
        std::ofstream out(std::filesystem::u8path(g.dir + "/report.json"), std::ios::trunc);
        out << g.report.dump(2) << '\n';
        out.close();
        std::printf("docstall: report -> %s/report.json ok=%d\n", g.dir.c_str(), (int)!g.failed);
        std::fflush(stdout);
        if (g.failed || !out) {
            FS::flushReport();
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

}  // namespace ui
