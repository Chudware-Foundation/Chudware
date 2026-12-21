#include "scenarios_internal.h"
#include "ui/feature_tree.h"
#include "../core/app_state.h"
#include "../core/frame_stats.h"
#include "../app_commands.h"
#include "../renderer.h"
#include "../render/splat_renderer.h"
#include "property_manager.h"
#include "sim_manager.h"
#include "sketch_mode.h"
#include "sketch3d_mode.h"
#include "ui_audit.h"
#include "widgets/ribbon.h"
#include "layout.h"
#include "copilot/copilot_internal.h"
#include "../render/id_pass.h"
#include "firmware/fw_workspace.h"
#include "engine_backend.h"
#include "ipc_client.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace scenario_detail {

static struct AgentLockHoldGate {
    std::string doc;
    std::atomic<bool> expectOld{false}, oldReady{false}, oldOk{false}, allowOld{false};
    std::atomic<bool> expectPreHold{false}, preHoldBlocked{false}, allowPreHold{false};
    std::atomic<bool> expectRelease{false}, releaseReady{false}, releaseOk{false};
    std::atomic<bool> expectCheckpoint{false}, checkpointBlocked{false}, allowCheckpoint{false};
    std::atomic<bool> timedOut{false};
    std::atomic<double> oldAt{0.0};
    nlohmann::json oldResult, releaseResult;
    std::string oldError, releaseError;
} g_agentLockGate;

static bool agentLockPrimary(const std::string& method, const nlohmann::json& params,
                      nlohmann::json& result, std::string& error, int timeout,
                      const std::atomic<bool>& cancelled) {
    if (cancelled.load()) { error = "aborted"; return false; }
    if (auto* client = engine::client())
        return client->call(method, params, result, error, timeout, {}, &cancelled);
    error = "primary engine connection is unavailable";
    return false;
}

static void agentLockGateWait(std::atomic<bool>& release, const std::atomic<bool>& cancelled) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!release.load() && !cancelled.load()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            g_agentLockGate.timedOut.store(true);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Shot-only interception preserves the real primary connection, response and FIFO.
static bool agentLockGatedPrimary(const std::string& method, const nlohmann::json& params,
                           nlohmann::json& result, std::string& error, int timeout,
                           const std::atomic<bool>& cancelled) {
    auto& gate = g_agentLockGate;
    const bool target = params.is_object() && params.value("doc_id", std::string()) == gate.doc;
    if (target && method == "doc_checkpoint" && gate.expectCheckpoint.exchange(false)) {
        gate.checkpointBlocked.store(true);
        agentLockGateWait(gate.allowCheckpoint, cancelled);
    }
    if (target && method == "edit_hold" && gate.expectPreHold.exchange(false)) {
        gate.preHoldBlocked.store(true);
        agentLockGateWait(gate.allowPreHold, cancelled);
    }
    const bool ok = agentLockPrimary(method, params, result, error, timeout, cancelled);
    if (target && method == "edit_hold" && gate.expectOld.exchange(false)) {
        gate.oldResult = result;
        gate.oldError = error;
        gate.oldOk.store(ok && result.is_object() && result.value("ok", false));
        gate.oldAt.store(pipingNow());
        gate.oldReady.store(true);
        agentLockGateWait(gate.allowOld, cancelled);
    } else if (target && method == "edit_release" && gate.expectRelease.exchange(false)) {
        gate.releaseResult = result;
        gate.releaseError = error;
        gate.releaseOk.store(ok && result.is_object() && result.value("ok", false));
        gate.releaseReady.store(true);
    }
    return ok;
}

// CHUDWARE_SHOT=agentlock: a real foreign write lands during an open human
// sketch; human edits and undo/redo remain available while a run is active.
struct AgentLockShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0.0;
    int previewRevision = -1;
    std::string dir, capture, queued, doc, sketch, box, conv, sketch3d, initialPoint;
    nlohmann::json report, baseline, before, sentinel, study;
    SceneShotInput input;
    bool pointerActive = false, gateInstalled = false;
    ImGuiID pointerId = 0;
    ImVec2 pointerPoint;
    std::string pointerOwner, pointerWindow;
    size_t actionIndex = 0;
    AppState* state = nullptr;
    std::unique_ptr<chudware_ipc::EngineClient> foreign;
    bool foreignHeld = false, toastOverride = false, savedSuppressToasts = false;
};
static AgentLockShot g_agentLock;

static void agentLockAbortGate() {
    auto& P = g_agentLock;
    if (!P.gateInstalled || !P.state) return;
    g_agentLockGate.allowOld.store(true);
    g_agentLockGate.allowPreHold.store(true);
    g_agentLockGate.allowCheckpoint.store(true);
    if (P.toastOverride) {
        P.state->suppressToasts = P.savedSuppressToasts;
        P.toastOverride = false;
    }
    if (P.foreign) {
        nlohmann::json released;
        std::string error;
        if (P.foreignHeld)
            P.foreign->call("edit_release", {{"doc_id", P.doc}}, released, error, 3000);
        P.foreign->disconnect();
        P.foreign.reset();
        P.foreignHeld = false;
    }
    P.state->rpc.shutdown(); // joins the owned RPC thread before the failure exit
    P.state->rpc.setPrimaryCaller(agentLockPrimary);
    nlohmann::json result;
    std::string error;
    if (auto* client = engine::client())
        client->call("edit_release", {{"doc_id", P.doc}}, result, error, 3000);
    P.report["gate_cleanup"] = {{"release", result}, {"error", error}};
    P.gateInstalled = false;
}

static bool agentLockCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_agentLock;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("[agentlock-shot] %s %s %s\n", ok ? "PASS" : "FAIL", name, evidence.dump().c_str());
    std::fflush(stdout);
    if (!ok) {
        agentLockAbortGate();
        ImGui::GetIO().AddMouseButtonEvent(0, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        P.failed = P.done = true;
        P.report["failure"] = name;
        P.queued.clear();
        P.capture = P.dir + "/agentlock_FAILED.png";
    }
    return ok;
}

static bool agentLockClick(const char* owner, const nlohmann::json* item, const char* window) {
    auto& P = g_agentLock;
    if (!P.pointerActive) {
        if (!item || !item->value("visible", false)) {
            shotScrollTo(owner, window, true, item);
            return false;
        }
        if (!agentLockCheck("hold_gesture_enabled_item",
                            item->value("enabled", false) && !item->value("text_only", false) &&
                            item->value("id", ImGuiID(0)) != 0,
                            {{"owner", owner}, {"item", *item}})) return false;
        P.pointerActive = true;
        P.pointerOwner = owner;
        P.pointerId = item->value("id", ImGuiID(0));
        P.pointerWindow = item->value("window", std::string());
        P.pointerPoint = shotPoint(*item);
        P.actionIndex = P.report["actions"].size();
        P.report["actions"].push_back({{"owner", owner}, {"item", *item},
                                       {"point", {P.pointerPoint.x, P.pointerPoint.y}},
                                       {"presses", 0}, {"releases", 0}, {"completed", false}});
    }
    if (!agentLockCheck("hold_gesture_same_owner", P.pointerOwner == owner,
                        {{"expected", P.pointerOwner}, {"actual", owner}})) return false;
    if (P.input.phase == 1) {
        nlohmann::json current;
        const bool found = ui::audit::observedItemById(P.pointerId, P.pointerWindow, current);
        bool stable = found && current.value("visible", false) && current.value("enabled", false);
        if (stable) {
            const auto& rect = current["rect"];
            stable = P.pointerPoint.x >= rect[0].get<float>() &&
                     P.pointerPoint.x < rect[2].get<float>() &&
                     P.pointerPoint.y >= rect[1].get<float>() &&
                     P.pointerPoint.y < rect[3].get<float>();
        }
        if (!agentLockCheck("hold_gesture_target_stable", stable,
                            {{"owner", owner}, {"current", current}})) return false;
        P.report["actions"][P.actionIndex]["presses"] = 1;
    } else if (P.input.phase == 2) {
        if (!agentLockCheck("hold_gesture_press_owned",
                            ImGui::GetCurrentContext()->ActiveId == P.pointerId,
                            {{"owner", owner}, {"target", P.pointerId},
                             {"active_id", ImGui::GetCurrentContext()->ActiveId}})) return false;
        P.report["actions"][P.actionIndex]["releases"] = 1;
    }
    if (!P.input.click(P.pointerPoint)) return false;
    P.report["actions"][P.actionIndex]["completed"] = true;
    P.pointerActive = false;
    return true;
}

static nlohmann::json agentLockDocumentState(const AppState& st) {
    nlohmann::json picks = nlohmann::json::array();
    for (const auto& item : st.selection.items())
        picks.push_back({{"body", item.hit.body_id}, {"kind", static_cast<int>(item.hit.kind)},
                         {"topo", item.hit.topo_id}, {"selector", item.selector},
                         {"pending", item.pending_resolve}, {"error", item.resolution_error}});
    return {{"doc", st.docMirror.docId()}, {"tab", st.activeTab}, {"tree", st.docMirror.tree()},
            {"revision", st.docMirror.revision()}, {"status", st.docMirror.featureStatus()},
            {"dirty", st.docTabs[st.activeTab].dirty}, {"selection", st.selectedFeatureId},
            {"picks", picks}, {"has_mesh", st.hasDocMesh}, {"bounds", uxVisibleBounds(st)},
            {"body_visibility", st.bodyVisible}, {"mesh_generation", st.meshGen()},
            {"pm", static_cast<uint64_t>(reinterpret_cast<uintptr_t>(st.propertyManager))}};
}

static nlohmann::json agentLockVisibleState(AppState& st) {
    auto* pm = st.propertyManager;
    const auto* field = uxField("fillet", "radius", "##dim");
    const ImGuiID id = field ? field->value("id", ImGuiID(0)) : 0;
    const auto* text = id ? ImGui::GetInputTextState(id) : nullptr;
    nlohmann::json callouts = nlohmann::json::array();
    for (const auto& item : pm->calloutItems(st))
        callouts.push_back({{"label", item.label}, {"value", item.value}});
    auto state = agentLockDocumentState(st);
    state.update({{"active", pm->active()}, {"form", pm->activeFormType()}, {"target", pm->targetId()},
                  {"accept_pending", pm->acceptPending()}, {"preview_pending", pm->previewPending()},
                  {"error", pm->previewError()}, {"warning", pm->previewWarning()},
                  {"inline_error", uxInlineError()}, {"callouts", callouts},
                  {"input_id", id}, {"input_active", id && ImGui::GetCurrentContext()->ActiveId == id},
                  {"input", text && text->TextA.Data ? text->TextA.Data : ""}});
    return state;
}

static int agentLockStaleToastCount(AppState& st) {
    std::lock_guard<std::mutex> lock(st.toastsMtx);
    int count = 0;
    for (const auto& toast : st.toasts)
        if (toast.msg.find("client is editing this part") != std::string::npos)
            count += toast.count;
    return count;
}

static nlohmann::json agentLockSketchOp(const char* name) {
    return {{"op", "add_feature"}, {"feature", {
        {"type", "sketch"}, {"name", name}, {"refs", {{"plane", "plane.top"}}},
        {"params", {{"entities", nlohmann::json::array({
            {{"id", "circle1"}, {"type", "circle"}, {"center", {0.0, 0.0}}, {"radius", 4.0}}
        })}, {"constraints", nlohmann::json::array()}}}}}};
}

void agentLockTick(AppState& st) {
    auto& P = g_agentLock;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "agentlock") == 0;
        if (!P.want) return;
        P.started = pipingNow();
        P.report = {{"scenario", "agentlock"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"actions", nlohmann::json::array()},
                    {"captures", nlohmann::json::array()}};
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120.0) {
        agentLockCheck("timeout", false, {{"step", P.step}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !P.capture.empty() ||
        (P.step < 16 && st.rpc.busy())) return;
    if (P.step >= 16) ui::audit::observedItems();
    if (P.gateInstalled && g_agentLockGate.timedOut.load()) {
        agentLockCheck("hold_gate_deadline", false, {{"step", P.step}}); return;
    }
    if (P.settle > 0) { --P.settle; return; }
    if (!P.queued.empty()) { P.capture = std::move(P.queued); P.queued.clear(); return; }
    auto shoot = [&](const char* name) {
        P.queued = P.dir + "/agentlock_" + name + ".png";
        P.settle = 4;
        ++P.step;
    };
    auto featureNamed = [&](const char* name) {
        const auto& tree = st.docMirror.tree();
        if (!tree.contains("features") || !tree["features"].is_array()) return false;
        for (const auto& feature : tree["features"])
            if (feature.value("name", std::string()) == name) return true;
        return false;
    };
    auto boxParam = [&](const char* key) {
        const auto& tree = st.docMirror.tree();
        if (!tree.contains("features") || !tree["features"].is_array()) return -1.0;
        for (const auto& feature : tree["features"]) {
            if (feature.value("id", std::string()) != P.box) continue;
            const auto& value = feature["params"][key];
            return value.is_object() ? value.value("value", -1.0) : value.get<double>();
        }
        return -1.0;
    };
    auto boxLength = [&]() { return boxParam("length"); };
    std::string err;
    switch (P.step) {
    case 0: {
        st.showRibbon = true;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        if (!agentLockCheck("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        P.doc = st.docMirror.docId();
        const auto r = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {
                {"type", "box"}, {"name", "Lock test block"},
                {"params", {{"length", {{"value", 30.0}, {"expr", nullptr}}},
                            {"width", {{"value", 20.0}, {"expr", nullptr}}},
                            {"height", {{"value", 8.0}, {"expr", nullptr}}},
                            {"centered", true}}}}}},
            agentLockSketchOp("Human sketch")
        }));
        if (!agentLockCheck("build_part", r.ok, {{"error", r.error_message}})) return;
        if (!r.aicm_path.empty()) { std::string le; st.loadDocMesh(r.aicm_path, le); }
        P.box = r.id_map.value("$0", std::string());
        P.sketch = r.id_map.value("$1", std::string());
        if (!agentLockCheck("open_human_sketch",
                            !P.sketch.empty() && st.sketchMode->enterForFeature(st, P.sketch),
                            {{"sketch", P.sketch}})) return;
        // This feature is younger than the sketch's cancel checkpoint: a revert loses it.
        const auto human = st.docMirror.applyOps(st.worker,
            nlohmann::json::array({agentLockSketchOp("Human work after checkpoint")}));
        if (!agentLockCheck("human_work_after_checkpoint", human.ok,
                            {{"revision", human.revision}, {"error", human.error_message}})) return;
        ui::ensureConversations(st);
        P.conv = "agentlock-background";
        Conversation conv;
        conv.id = P.conv;
        conv.title = "Document editing agent";
        conv.projectDir = st.workspaceDir;
        st.conversations.push_back(std::move(conv));
        st.runFor(P.conv)->running.store(true);
        ++P.step;
        P.settle = 4;
        return;
    }
    case 1: {
        const auto ops = nlohmann::json::array({agentLockSketchOp("Foreign agent feature")});
#ifndef __EMSCRIPTEN__
        if (!agentLockCheck("daemon_required", engine::daemonMode(), {})) return;
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp";
        options.allowSpawn = false;
        nlohmann::json result;
        bool ok = foreign.connectOrSpawn(options, err) &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}}, result, err, 15000) &&
            foreign.call("doc_apply_ops",
                {{"doc_id", P.doc}, {"base_revision", st.docMirror.revision()}, {"ops", ops}},
                result, err, 15000);
        ok = ok && !result.contains("code") && result.contains("revision");
        if (!agentLockCheck("real_foreign_write", ok, {{"error", err}, {"result", result}})) return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        ++P.step;
        P.settle = 4;
        return;
    }
    case 2: {
        if (!agentLockCheck("human_sketch_remains_open_during_foreign_edit",
                            st.sketchMode->active() && st.runFor(P.conv)->running.load(),
                            {{"sketch_active", st.sketchMode->active()}})) return;
        if (!agentLockCheck("foreign_revision_visible",
                            st.docMirror.resync(st.worker) && featureNamed("Foreign agent feature"),
                            {{"tree", st.docMirror.tree()}})) return;
        const auto human = st.docMirror.applyOps(st.worker,
            nlohmann::json::array({agentLockSketchOp("Human parallel edit")}));
        if (!agentLockCheck("human_mutation_while_run_active",
                            human.ok && st.runFor(P.conv)->running.load(),
                            {{"revision", human.revision}, {"error", human.error_message}})) return;
        st.sketchMode->exitSketch(st, true);
        if (!agentLockCheck("both_edit_streams_survive",
                            st.docMirror.resync(st.worker) && featureNamed("Human sketch") &&
                            featureNamed("Human work after checkpoint") &&
                            featureNamed("Foreign agent feature") && featureNamed("Human parallel edit"),
                            {{"tree", st.docMirror.tree()}})) return;
        const auto undo = st.docUndo();
        if (!agentLockCheck("undo_while_run_active", undo.ok && st.runFor(P.conv)->running.load(),
                            {{"error", undo.error_message}})) return;
        const auto redo = st.docRedo();
        if (!agentLockCheck("redo_preserves_both_streams", redo.ok &&
                            featureNamed("Foreign agent feature") && featureNamed("Human parallel edit"),
                            {{"error", redo.error_message}})) return;
        shoot("01_collaborative_edit");
        return;
    }
    case 3:
        if (!agentLockCheck("human_can_reopen_sketch_while_run_active",
                            st.runFor(P.conv)->running.load() &&
                            st.sketchMode->enterForFeature(st, P.sketch),
                            {{"sketch", P.sketch}})) return;
        st.sketchMode->exitSketch(st, true);
        if (!agentLockCheck("edits_retained_after_sketch",
                            st.docMirror.resync(st.worker) && featureNamed("Foreign agent feature") &&
                            featureNamed("Human parallel edit"),
                            {{"tree", st.docMirror.tree()}})) return;
        shoot("02_collaborative_sketch");
        return;
    case 4:
        P.previewRevision = st.docMirror.revision();
        if (!agentLockCheck("pm_open_without_peer", st.propertyManager->openForEdit(st, P.box),
                            {{"box", P.box}})) return;
        if (!agentLockCheck("pm_preview_without_peer", st.propertyManager->dragSetDim("length", 37.0),
                            {})) return;
        ++P.step; return;
    case 5:
        if (st.docMirror.revision() <= P.previewRevision || boxLength() != 37.0) return;
        if (!agentLockCheck("pm_cancel_without_peer", st.propertyManager->cancelEdits(st),
                            {{"preview_length", boxLength()}})) return;
        ++P.step; return;
    case 6:
        if (st.propertyManager->active()) return;
        if (!agentLockCheck("pm_cancel_restores_only_preview",
                            st.docMirror.resync(st.worker) && boxLength() == 30.0 &&
                            featureNamed("Foreign agent feature") && featureNamed("Human parallel edit"),
                            {{"length", boxLength()}, {"tree", st.docMirror.tree()}})) return;
        P.previewRevision = st.docMirror.revision();
        if (!agentLockCheck("pm_open_for_peer_race", st.propertyManager->openForEdit(st, P.box), {})) return;
        if (!agentLockCheck("pm_preview_for_peer_race", st.propertyManager->dragSetDim("length", 42.0), {})) return;
        ++P.step; return;
    case 7: {
        if (st.docMirror.revision() <= P.previewRevision || boxLength() != 42.0) return;
#ifndef __EMSCRIPTEN__
        // Simulate the hold ending while the form remains open. The foreign
        // write then uses the normal daemon attachment/serialization path.
        nlohmann::json result;
        auto* primary = engine::client();
        const bool released = primary && primary->call("edit_release", {{"doc_id", P.doc}},
                                                       result, err, 15000) &&
                              !result.contains("code");
        if (!agentLockCheck("pm_hold_released_for_peer", released, {{"error", err}, {"result", result}})) return;
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp"; options.allowSpawn = false;
        bool ok = foreign.connectOrSpawn(options, err) &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}}, result, err, 15000) &&
            foreign.call("doc_apply_ops", {{"doc_id", P.doc}, {"base_revision", st.docMirror.revision()},
                {"ops", nlohmann::json::array({agentLockSketchOp("Peer during PM preview")})}},
                result, err, 15000) && !result.contains("code");
        if (!agentLockCheck("peer_mutation_during_pm", ok, {{"error", err}, {"result", result}})) return;
        if (!agentLockCheck("pm_stale_cancel_refuses_follow_on",
                            !st.propertyManager->cancelEdits(st), {})) return;
        ++P.step; return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
    }
    case 8:
        if (st.propertyManager->active()) return;
        if (!agentLockCheck("pm_stale_cancel_keeps_both_writers",
                            st.docMirror.resync(st.worker) && boxLength() == 42.0 &&
                            featureNamed("Peer during PM preview") &&
                            featureNamed("Human parallel edit") && st.runFor(P.conv)->running.load(),
                            {{"length", boxLength()}, {"tree", st.docMirror.tree()}})) return;
        shoot("03_pm_concurrent_cancel");
        return;
    case 9:
        if (!agentLockCheck("pm_open_for_rebase", st.propertyManager->openForEdit(st, P.box), {})) return;
        ++P.step; return;
    case 10: {
#ifndef __EMSCRIPTEN__
        nlohmann::json result;
        auto* primary = engine::client();
        const bool released = primary && primary->call("edit_release", {{"doc_id", P.doc}},
                                                       result, err, 15000) &&
                              !result.contains("code");
        if (!agentLockCheck("pm_rebase_hold_released", released, {{"error", err}, {"result", result}})) return;
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp"; options.allowSpawn = false;
        const bool ok = foreign.connectOrSpawn(options, err) &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}}, result, err, 15000) &&
            foreign.call("doc_apply_ops", {{"doc_id", P.doc}, {"base_revision", st.docMirror.revision()},
                {"ops", nlohmann::json::array({
                    {{"op", "edit_feature"}, {"id", P.box}, {"params", {{"height", 13.0}}}}
                })}}, result, err, 15000) && !result.contains("code");
        if (!agentLockCheck("peer_changes_height_in_open_pm", ok, {{"error", err}, {"result", result}})) return;
        if (!agentLockCheck("pm_refreshes_foreign_revision",
                            st.docMirror.resync(st.worker) && boxParam("height") == 13.0,
                            {{"tree", st.docMirror.tree()}})) return;
        if (!agentLockCheck("pm_stale_human_length_gesture",
                            st.propertyManager->dragSetDim("length", 47.0), {})) return;
        P.settle = 8; ++P.step; return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
    }
    case 11: {
        nlohmann::json displayed = nlohmann::json::object();
        for (const auto& item : st.propertyManager->calloutItems(st)) displayed[item.label] = item.value;
        if (!agentLockCheck("pm_stale_payload_reloaded_without_write",
                            st.propertyManager->active() && boxLength() == 42.0 &&
                            boxParam("height") == 13.0 && displayed.value("Height", "") == "13 mm",
                            {{"length", boxLength()}, {"height", boxParam("height")}, {"displayed", displayed}})) return;
        P.previewRevision = st.docMirror.revision();
        if (!agentLockCheck("pm_fresh_human_length_gesture",
                            st.propertyManager->dragSetDim("length", 47.0), {})) return;
        ++P.step; return;
    }
    case 12:
        if (st.docMirror.revision() <= P.previewRevision || boxLength() != 47.0) return;
        if (!agentLockCheck("pm_fresh_edit_preserves_peer_height",
                            boxParam("height") == 13.0, {{"tree", st.docMirror.tree()}})) return;
        st.propertyManager->closeIfActive();
        shoot("04_pm_rebased");
        return;
    case 13:
        if (!agentLockCheck("sketch3d_open_during_run", st.sketch3dMode &&
                            st.sketch3dMode->enterNew(st) && st.runFor(P.conv)->running.load(), {})) return;
        P.sketch3d = st.sketch3dMode->sketchId();
        P.initialPoint = st.sketch3dMode->scenarioAddPoint(st, Vec3{1.0f, 2.0f, 3.0f});
        if (!agentLockCheck("sketch3d_initial_human_point", !P.initialPoint.empty(),
                            {{"id", P.initialPoint}})) return;
        ++P.step; return;
    case 14: {
#ifndef __EMSCRIPTEN__
        nlohmann::json entities;
        for (const auto& feature : st.docMirror.tree()["features"])
            if (feature.value("id", std::string()) == P.sketch3d)
                entities = feature["params"]["entities"];
        if (!agentLockCheck("sketch3d_native_entities", entities.is_array(),
                            {{"entities", entities}})) return;
        entities.push_back({{"id", "e77"}, {"type", "point"}, {"construction", false},
                            {"p", {5.0, 6.0, 7.0}}});
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp"; options.allowSpawn = false;
        nlohmann::json result;
        const bool ok = foreign.connectOrSpawn(options, err) &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}}, result, err, 15000) &&
            foreign.call("doc_apply_ops", {{"doc_id", P.doc}, {"base_revision", st.docMirror.revision()},
                {"ops", nlohmann::json::array({
                    {{"op", "edit_feature"}, {"id", P.sketch3d}, {"params", {{"entities", entities}}}}
                })}}, result, err, 15000) && !result.contains("code");
        if (!agentLockCheck("peer_adds_sketch3d_point", ok, {{"error", err}, {"result", result}})) return;
        if (!agentLockCheck("sketch3d_refreshes_foreign_revision", st.docMirror.resync(st.worker),
                            {{"revision", st.docMirror.revision()}})) return;
        const int peerRevision = st.docMirror.revision();
        const std::string rejected = st.sketch3dMode->scenarioAddPoint(st, Vec3{8.0f, 9.0f, 10.0f});
        if (!agentLockCheck("sketch3d_stale_payload_rejected",
                            rejected.empty() && st.docMirror.revision() == peerRevision,
                            {{"returned_id", rejected}, {"revision", st.docMirror.revision()}})) return;
        const std::string fresh = st.sketch3dMode->scenarioAddPoint(st, Vec3{8.0f, 9.0f, 10.0f});
        if (!agentLockCheck("sketch3d_fresh_point_added", !fresh.empty() && fresh != "e77",
                            {{"returned_id", fresh}})) return;
        nlohmann::json after;
        for (const auto& feature : st.docMirror.tree()["features"])
            if (feature.value("id", std::string()) == P.sketch3d)
                after = feature["params"]["entities"];
        bool haveInitial = false, havePeer = false, haveFresh = false;
        if (after.is_array()) for (const auto& entity : after) {
            const std::string id = entity.value("id", std::string());
            haveInitial |= id == P.initialPoint;
            havePeer |= id == "e77";
            haveFresh |= id == fresh;
        }
        if (!agentLockCheck("sketch3d_fresh_edit_preserves_peer_entities",
                            haveInitial && havePeer && haveFresh,
                            {{"entities", after}})) return;
        st.sketch3dMode->exitSketch(st, true);
        shoot("05_sketch3d_rebased");
        return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
    }
    case 15: {
        st.activeWorkspace = AppState::Workspace::Model;
        st.ribbonTab = AppState::RT_Features;
        st.leftPaneTab = AppState::LP_FeatureManager;
        ui::audit::AuditOptions options;
        options.regions = ui::audit::RegionLeftPane | ui::audit::RegionRibbon |
                          ui::audit::RegionFloating | ui::audit::RegionChrome;
        options.frames = 1000000;
        options.maxFrames = 0;
        options.maxPathQueries = 0;
        if (!agentLockCheck("hold_audit_started", ui::audit::begin("agentlock_hold", options), {})) return;
        P.step = 16;
        P.settle = 4;
        return;
    }
    case 16:
        if (agentLockClick("Lock test block", uxFeatureRow("Lock test block"), "FeatureManager")) {
            if (!agentLockCheck("hold_real_feature_selection", st.selectedFeatureId == P.box,
                                {{"selected", st.selectedFeatureId}, {"box", P.box}})) return;
            P.step = 17;
        }
        return;
    case 17: {
        if (st.rpc.busy()) return;
        auto& gate = g_agentLockGate;
        gate.doc = P.doc;
        gate.expectOld.store(true);
        P.state = &st;
        P.gateInstalled = true;
        P.baseline = agentLockDocumentState(st);
        st.rpc.setPrimaryCaller(agentLockGatedPrimary);
        if (!agentLockCheck("hold_a_editor_open",
                            st.docMirror.docId() == P.doc &&
                            st.propertyManager->openForEdit(st, P.box),
                            {{"baseline", P.baseline}})) return;
        P.step = 18;
        return;
    }
    case 18: {
        auto& gate = g_agentLockGate;
        if (!gate.oldReady.load()) return;
#ifndef __EMSCRIPTEN__
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp";
        options.allowSpawn = false;
        nlohmann::json attached, busy;
        std::string foreignError;
        const bool connected = foreign.connectOrSpawn(options, foreignError);
        const bool attachedOk = connected &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}},
                         attached, foreignError, 15000);
        const bool acquired = attachedOk &&
            foreign.call("edit_hold", {{"doc_id", P.doc}}, busy, foreignError, 15000);
        foreign.disconnect();
        if (!agentLockCheck("hold_a_real_owned_lease",
                            gate.oldOk.load() && attachedOk && !acquired &&
                            busy.is_object() && busy.value("code", std::string()) == "busy_preview" &&
                            !gate.allowOld.load() && gate.oldResult.value("hold_secs", 0) > 0,
                            {{"old_result", gate.oldResult}, {"old_error", gate.oldError},
                             {"foreign_attach", attached}, {"foreign_reply", busy},
                             {"foreign_error", foreignError}})) return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        // The checkpoint was ahead of this hold in the real FIFO. Allow its callback
        // to drain before issuing the ordinary user Cancel.
        P.settle = 3;
        P.step = 19;
        return;
    }
    case 19:
        if (!P.pointerActive) g_agentLockGate.expectRelease.store(true);
        if (agentLockClick("##pm_cancel", shotItem("##pm_cancel", true, nullptr), nullptr))
            P.step = 20;
        return;
    case 20: {
        auto& gate = g_agentLockGate;
        if (!agentLockCheck("hold_a_real_cancel_before_old_reply",
                            !st.propertyManager->active() && gate.oldReady.load() &&
                            !gate.allowOld.load() && st.docMirror.docId() == P.doc &&
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.docMirror.revision() == P.baseline["revision"],
                            {{"baseline", P.baseline}, {"tree", st.docMirror.tree()}})) return;
        P.sentinel = nullptr;
        st.rpc.callPrimary("doc_tree", {{"doc_id", P.doc}}, [&P](const core::RpcResult& result) {
            P.sentinel = {{"ok", result.ok}, {"result", result.result}, {"error", result.err}};
        });
        gate.expectCheckpoint.store(true);
        P.step = 21;
        return;
    }
    case 21: {
        const auto* item = uxRibbonItem("fillet");
        const auto current = ui::commandAvailability("fillet", ui::commandContext(st));
        const auto shown = ui::ribbonCommandAvailability("fillet");
        if (!P.pointerActive &&
            !agentLockCheck("hold_b_real_ribbon_available",
                            item && item->value("visible", false) && item->value("enabled", false) &&
                            current.visible && current.enabled && shown.visible && shown.enabled,
                            {{"item", item ? *item : nlohmann::json()},
                             {"reason", current.reason ? current.reason : ""}})) return;
        if (agentLockClick("fillet", item, "##RibbonBar")) P.step = 22;
        return;
    }
    case 22:
        if (!agentLockCheck("hold_b_same_pm_real_form",
                            st.propertyManager->active() && st.propertyManager->activeFormType() == "fillet" &&
                            st.propertyManager->targetId().empty() &&
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(st.propertyManager)) ==
                                P.baseline["pm"].get<uint64_t>() &&
                            g_agentLockGate.oldReady.load() && !g_agentLockGate.allowOld.load(),
                            {{"form", st.propertyManager->activeFormType()},
                             {"target", st.propertyManager->targetId()}, {"baseline", P.baseline}})) return;
        if (agentLockClick("=##dim_txt", uxField("fillet", "radius", "=##dim_txt"), "FeatureManager"))
            P.step = 23;
        return;
    case 23:
        if (agentLockClick("##dim", uxField("fillet", "radius", "##dim"), "FeatureManager")) P.step = 24;
        return;
    case 24:
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_A, true);
        P.step = 25; return;
    case 25:
        ImGui::GetIO().AddKeyEvent(ImGuiKey_A, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        P.step = 26; return;
    case 26:
        ImGui::GetIO().AddInputCharactersUTF8("not-a-dimension");
        P.report["actions"].push_back({{"action", "type dimension"},
                                        {"form", "fillet"}, {"field", "radius"},
                                        {"text", "not-a-dimension"}});
        P.step = 27; return;
    case 27: {
        const auto state = agentLockVisibleState(st);
        if (!agentLockCheck("hold_b_real_live_draft", state.value("input_active", false) &&
                            state.value("input", std::string()) == "not-a-dimension",
                            {{"state", state}})) return;
        P.step = 28; return;
    }
    case 28:
        if (P.input.key(ImGuiKey_Enter)) P.step = 280;
        return;
    case 280:
        if (agentLockClick("##dim", uxField("fillet", "radius", "##dim"), "FeatureManager"))
            P.step = 29;
        return;
    case 29: {
        P.before = agentLockVisibleState(st);
        if (!agentLockCheck("hold_b_snapshot_before_old_reply",
                            P.before.value("active", false) && P.before.value("form", "") == "fillet" &&
                            P.before.value("target", "") == "" &&
                            P.before.value("input_active", false) &&
                            P.before.value("input", "") == "not-a-dimension" &&
                            P.before.value("inline_error", false) && P.before.value("error", "") == "" &&
                            agentLockDocumentState(st) == P.baseline &&
                            g_agentLockGate.oldReady.load() && !g_agentLockGate.allowOld.load(),
                            {{"state", P.before}, {"baseline", P.baseline}})) return;
        g_agentLockGate.allowOld.store(true);
        P.step = 30;
        return;
    }
    case 30: {
        auto& gate = g_agentLockGate;
        if (P.sentinel.is_null() || !gate.checkpointBlocked.load() || !gate.releaseReady.load()) return;
#ifndef __EMSCRIPTEN__
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp";
        options.allowSpawn = false;
        nlohmann::json attached, hold, release;
        std::string foreignError;
        const bool connected = foreign.connectOrSpawn(options, foreignError);
        const bool attachedOk = connected &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}},
                         attached, foreignError, 15000);
        const bool held = attachedOk &&
            foreign.call("edit_hold", {{"doc_id", P.doc}}, hold, foreignError, 15000) &&
            hold.is_object() && hold.value("ok", false);
        const bool released = held &&
            foreign.call("edit_release", {{"doc_id", P.doc}}, release, foreignError, 15000) &&
            release.is_object() && release.value("ok", false);
        foreign.disconnect();
        const double age = pipingNow() - gate.oldAt.load();
        if (!agentLockCheck("hold_a_released_before_b_checkpoint",
                            P.sentinel.is_object() && P.sentinel.value("ok", false) &&
                            P.sentinel["result"].is_object() &&
                            P.sentinel["result"].value("revision", -1) == P.baseline["revision"] &&
                            P.sentinel["result"].value("tree", nlohmann::json()) == P.baseline["tree"] &&
                            gate.releaseOk.load() &&
                            age < gate.oldResult.value("hold_secs", 0) && held && released &&
                            gate.checkpointBlocked.load() && !gate.allowCheckpoint.load(),
                            {{"sentinel", P.sentinel}, {"a_release", gate.releaseResult},
                             {"a_release_error", gate.releaseError}, {"age_seconds", age},
                             {"lease_seconds", gate.oldResult.value("hold_secs", 0)},
                             {"foreign_attach", attached}, {"foreign_hold", hold},
                             {"foreign_release", release}, {"foreign_error", foreignError}})) return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        gate.allowCheckpoint.store(true);
        P.step = 31;
        return;
    }
    case 31: {
        if (st.rpc.busy()) return;
        const auto after = agentLockVisibleState(st);
        if (!agentLockCheck("hold_old_callback_preserves_b",
                            after == P.before && !g_agentLockGate.timedOut.load(),
                            {{"before", P.before}, {"after", after}, {"sentinel", P.sentinel}})) return;
        P.step = 32;
        return;
    }
    case 32:
        if (agentLockClick("##pm_cancel", shotItem("##pm_cancel", true, nullptr), nullptr))
            P.step = 33;
        return;
    case 33: {
        if (st.rpc.busy() || st.propertyManager->active()) return;
        if (!agentLockCheck("hold_b_real_cancel_preserves_document",
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.docMirror.revision() == P.baseline["revision"] &&
                            st.selectedFeatureId == P.baseline["selection"],
                            {{"tree", st.docMirror.tree()}, {"baseline", P.baseline}})) return;
        auto& gate = g_agentLockGate;
        gate.oldReady.store(false);
        gate.oldOk.store(false);
        gate.allowOld.store(false);
        gate.expectOld.store(true);
        gate.preHoldBlocked.store(false);
        gate.allowPreHold.store(false);
        gate.expectPreHold.store(true);
        gate.expectRelease.store(false);
        gate.releaseReady.store(false);
        gate.releaseOk.store(false);
        gate.expectCheckpoint.store(false);
        gate.oldResult = nullptr;
        gate.oldError.clear();
        gate.releaseResult = nullptr;
        gate.releaseError.clear();
        P.step = 40;
        return;
    }
    case 40:
        if (!agentLockCheck("busy_hold_a_editor_open",
                            st.propertyManager->openForEdit(st, P.box) &&
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(st.propertyManager)) ==
                                P.baseline["pm"].get<uint64_t>(),
                            {{"baseline", P.baseline}})) return;
        P.step = 41;
        return;
    case 41: {
        auto& gate = g_agentLockGate;
        if (!gate.preHoldBlocked.load()) return;
#ifndef __EMSCRIPTEN__
        P.foreign = std::make_unique<chudware_ipc::EngineClient>();
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp";
        options.allowSpawn = false;
        nlohmann::json attached, held;
        std::string foreignError;
        const bool connected = P.foreign->connectOrSpawn(options, foreignError);
        const bool attachedOk = connected &&
            P.foreign->call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}},
                            attached, foreignError, 15000);
        P.foreignHeld = attachedOk &&
            P.foreign->call("edit_hold", {{"doc_id", P.doc}}, held, foreignError, 15000) &&
            held.is_object() && held.value("ok", false);
        if (!agentLockCheck("busy_hold_foreign_real_lease_after_checkpoint",
                            P.foreignHeld && gate.preHoldBlocked.load() && !gate.allowPreHold.load(),
                            {{"attach", attached}, {"hold", held}, {"error", foreignError}})) return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        gate.allowPreHold.store(true);
        P.step = 42;
        return;
    }
    case 42: {
        auto& gate = g_agentLockGate;
        if (!gate.oldReady.load()) return;
#ifndef __EMSCRIPTEN__
        nlohmann::json released;
        std::string foreignError;
        const bool releasedOk = P.foreign && P.foreignHeld &&
            P.foreign->call("edit_release", {{"doc_id", P.doc}}, released, foreignError, 15000) &&
            released.is_object() && released.value("ok", false);
        if (!agentLockCheck("busy_hold_real_old_rejection_gated",
                            !gate.oldOk.load() && gate.oldResult.is_object() &&
                            gate.oldResult.value("code", std::string()) == "busy_preview" &&
                            !gate.allowOld.load() && releasedOk,
                            {{"old_result", gate.oldResult}, {"old_error", gate.oldError},
                             {"foreign_release", released}, {"foreign_error", foreignError}})) return;
        P.foreignHeld = false;
        P.foreign->disconnect();
        P.foreign.reset();
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        P.settle = 3;
        P.step = 43;
        return;
    }
    case 43:
        if (!P.pointerActive) g_agentLockGate.expectRelease.store(true);
        if (agentLockClick("##pm_cancel", shotItem("##pm_cancel", true, nullptr), nullptr)) P.step = 44;
        return;
    case 44:
        if (!agentLockCheck("busy_hold_a_real_cancel_before_reply",
                            !st.propertyManager->active() && !g_agentLockGate.allowOld.load() &&
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.docMirror.revision() == P.baseline["revision"],
                            {{"tree", st.docMirror.tree()}, {"baseline", P.baseline}})) return;
        P.sentinel = nullptr;
        st.rpc.callPrimary("doc_tree", {{"doc_id", P.doc}}, [&P](const core::RpcResult& result) {
            P.sentinel = {{"ok", result.ok}, {"result", result.result}, {"error", result.err}};
        });
        P.step = 45;
        return;
    case 45: {
        const auto* item = uxRibbonItem("fillet");
        const auto current = ui::commandAvailability("fillet", ui::commandContext(st));
        const auto shown = ui::ribbonCommandAvailability("fillet");
        if (!P.pointerActive &&
            !agentLockCheck("busy_hold_b_real_ribbon_available",
                            item && item->value("visible", false) && item->value("enabled", false) &&
                            current.visible && current.enabled && shown.visible && shown.enabled,
                            {{"item", item ? *item : nlohmann::json()},
                             {"reason", current.reason ? current.reason : ""}})) return;
        if (agentLockClick("fillet", item, "##RibbonBar")) P.step = 46;
        return;
    }
    case 46:
        if (!agentLockCheck("busy_hold_b_same_pm_real_form",
                            st.propertyManager->active() && st.propertyManager->activeFormType() == "fillet" &&
                            st.propertyManager->targetId().empty() &&
                            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(st.propertyManager)) ==
                                P.baseline["pm"].get<uint64_t>() && !g_agentLockGate.allowOld.load(),
                            {{"form", st.propertyManager->activeFormType()}, {"baseline", P.baseline}})) return;
        if (agentLockClick("=##dim_txt", uxField("fillet", "radius", "=##dim_txt"), "FeatureManager"))
            P.step = 47;
        return;
    case 47:
        if (agentLockClick("##dim", uxField("fillet", "radius", "##dim"), "FeatureManager")) P.step = 48;
        return;
    case 48:
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_A, true);
        P.step = 49; return;
    case 49:
        ImGui::GetIO().AddKeyEvent(ImGuiKey_A, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        P.step = 50; return;
    case 50:
        ImGui::GetIO().AddInputCharactersUTF8("busy-hold-draft");
        P.report["actions"].push_back({{"action", "type dimension"},
                                        {"form", "fillet"}, {"field", "radius"},
                                        {"text", "busy-hold-draft"}});
        P.step = 51; return;
    case 51: {
        const auto state = agentLockVisibleState(st);
        if (!agentLockCheck("busy_hold_b_real_live_draft",
                            state.value("input_active", false) &&
                            state.value("input", std::string()) == "busy-hold-draft",
                            {{"state", state}})) return;
        P.step = 52; return;
    }
    case 52:
        if (P.input.key(ImGuiKey_Enter)) P.step = 520;
        return;
    case 520:
        if (agentLockClick("##dim", uxField("fillet", "radius", "##dim"), "FeatureManager"))
            P.step = 53;
        return;
    case 53: {
        P.before = agentLockVisibleState(st);
        if (!agentLockCheck("busy_hold_b_snapshot_before_old_reply",
                            P.before.value("active", false) && P.before.value("form", "") == "fillet" &&
                            P.before.value("target", "") == "" && P.before.value("input_active", false) &&
                            P.before.value("input", "") == "busy-hold-draft" &&
                            P.before.value("inline_error", false) && P.before.value("error", "") == "" &&
                            agentLockDocumentState(st) == P.baseline &&
                            g_agentLockGate.oldReady.load() && !g_agentLockGate.allowOld.load(),
                            {{"state", P.before}, {"baseline", P.baseline}})) return;
        P.savedSuppressToasts = st.suppressToasts;
        P.toastOverride = true;
        st.suppressToasts = false;
        P.baseline["busy_toasts"] = agentLockStaleToastCount(st);
        g_agentLockGate.allowOld.store(true);
        P.step = 54;
        return;
    }
    case 54: {
        if (st.rpc.busy()) return;
        const auto after = agentLockVisibleState(st);
        const int staleToasts = agentLockStaleToastCount(st);
        if (!agentLockCheck("busy_hold_old_callback_preserves_b",
                            P.sentinel.is_object() && P.sentinel.value("ok", false) &&
                            P.sentinel["result"].is_object() &&
                            P.sentinel["result"].value("revision", -1) == P.baseline["revision"] &&
                            P.sentinel["result"].value("tree", nlohmann::json()) == P.baseline["tree"] &&
                            g_agentLockGate.releaseReady.load() && g_agentLockGate.releaseOk.load() &&
                            after == P.before && staleToasts == P.baseline["busy_toasts"].get<int>() &&
                            !g_agentLockGate.timedOut.load(),
                            {{"before", P.before}, {"after", after}, {"sentinel", P.sentinel},
                             {"old_busy", g_agentLockGate.oldResult},
                             {"stale_toasts", staleToasts}})) return;
#ifndef __EMSCRIPTEN__
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp";
        options.allowSpawn = false;
        nlohmann::json attached, busy;
        std::string foreignError;
        const bool connected = foreign.connectOrSpawn(options, foreignError);
        const bool attachedOk = connected &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}},
                         attached, foreignError, 15000);
        const bool held = attachedOk &&
            foreign.call("edit_hold", {{"doc_id", P.doc}}, busy, foreignError, 15000);
        foreign.disconnect();
        if (!agentLockCheck("busy_hold_b_actually_owns_lease",
                            attachedOk && !held && busy.is_object() &&
                            busy.value("code", std::string()) == "busy_preview",
                            {{"attach", attached}, {"reply", busy}, {"error", foreignError}})) return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        P.baseline["b_hold_probe_at"] = pipingNow();
        P.step = 55;
        return;
    }
    case 55:
        if (agentLockClick("##pm_cancel", shotItem("##pm_cancel", true, nullptr), nullptr)) P.step = 56;
        return;
    case 56: {
        if (st.rpc.busy() || st.propertyManager->active()) return;
#ifndef __EMSCRIPTEN__
        chudware_ipc::EngineClient foreign;
        chudware_ipc::EngineClient::Options options;
        options.clientKind = "mcp";
        options.allowSpawn = false;
        nlohmann::json attached, held, released;
        std::string foreignError;
        const bool connected = foreign.connectOrSpawn(options, foreignError);
        const bool attachedOk = connected &&
            foreign.call("attach_doc", {{"doc_id", P.doc}, {"mode", "rw"}},
                         attached, foreignError, 15000);
        const bool acquired = attachedOk &&
            foreign.call("edit_hold", {{"doc_id", P.doc}}, held, foreignError, 15000) &&
            held.is_object() && held.value("ok", false);
        const bool releasedOk = acquired &&
            foreign.call("edit_release", {{"doc_id", P.doc}}, released, foreignError, 15000) &&
            released.is_object() && released.value("ok", false);
        foreign.disconnect();
        if (!agentLockCheck("busy_hold_b_cancel_releases_owned_lease",
                            acquired && releasedOk &&
                            pipingNow() - P.baseline["b_hold_probe_at"].get<double>() <
                                held.value("hold_secs", 0) &&
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.docMirror.revision() == P.baseline["revision"] &&
                            st.selectedFeatureId == P.baseline["selection"] &&
                            agentLockStaleToastCount(st) == P.baseline["busy_toasts"].get<int>(),
                            {{"attach", attached}, {"hold", held}, {"release", released},
                             {"error", foreignError}, {"tree", st.docMirror.tree()}})) return;
#else
        agentLockCheck("native_daemon_required", false, {}); return;
#endif
        st.suppressToasts = P.savedSuppressToasts;
        P.toastOverride = false;
        st.rpc.setPrimaryCaller(agentLockPrimary);
        P.gateInstalled = false;
        P.step = 57;
        return;
    }
    case 57:
        if (agentLockClick("##ws_2", shotItem("##ws_2", true, "##MainMenuBar"), "##MainMenuBar")) {
            P.step = 58;
            P.settle = 8;
        }
        return;
    case 58:
        if (!agentLockCheck("daemon_study_simulate_workspace",
                            st.activeWorkspace == AppState::Workspace::Simulate &&
                            st.docMirror.docId() == P.doc &&
                            st.activeTab == P.baseline["tab"].get<int>(),
                            {{"workspace", static_cast<int>(st.activeWorkspace)},
                             {"doc", st.docMirror.docId()}, {"tab", st.activeTab}})) return;
        if (agentLockClick("Static", shotItem("Static", true, "##RibbonBar"), "##RibbonBar")) {
            P.step = 59;
            P.settle = 4;
        }
        return;
    case 59: {
        const auto context = ui::commandContext(st);
        if (st.rpc.busy() || context.studyListPending || context.simCreationPending ||
            !context.studyFactsCurrent) return;
        const auto available = ui::commandAvailability("sim_new_static", context);
        const auto displayed = ui::ribbonCommandAvailability("sim_new_static");
        const auto* caret = uxRibbonDropItem("sim_new_picker");
        nlohmann::json list;
        std::string listError;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", P.doc}}, list, listError, 15000);
        if (!agentLockCheck("daemon_study_real_empty_origin",
                            engine::daemonMode() && st.simManager &&
                            st.activeWorkspace == AppState::Workspace::Simulate &&
                            st.docMirror.docId() == P.doc && context.activeDocId == P.doc &&
                            st.activeTab == P.baseline["tab"].get<int>() &&
                            st.docMirror.revision() == P.baseline["revision"] &&
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.simManager->studyCount() == 0 && st.simManager->activeStudyId().empty() &&
                            listed && list.is_object() && list.value("studies", nlohmann::json()).is_array() &&
                            list["studies"].empty() && available.visible && available.enabled &&
                            displayed.visible && displayed.enabled && caret &&
                            caret->value("visible", false) && caret->value("enabled", false),
                            {{"native", list}, {"error", listError},
                             {"caret", caret ? *caret : nlohmann::json()},
                             {"reason", available.reason ? available.reason : ""},
                             {"doc", st.docMirror.docId()}, {"revision", st.docMirror.revision()}})) return;
        P.study = {{"before", list}, {"doc", P.doc}, {"revision", st.docMirror.revision()},
                   {"tab", st.activeTab}, {"count", st.simManager->studyCount()},
                   {"barrier", nullptr}, {"pending_observed", false}};
        P.step = 60;
        return;
    }
    case 60:
        if (agentLockClick("sim_new_picker_caret", uxRibbonDropItem("sim_new_picker"), "##RibbonBar")) {
            P.step = 61;
            P.settle = 2;
        }
        return;
    case 61: {
        const auto* row = uxRibbonPopupRow("sim_new_static", "##fr");
        if (!P.pointerActive && (!row || !row->value("visible", false))) {
            shotScrollTo("sim_new_static", "##Popup_", true, row);
            return;
        }
        if (!P.pointerActive && !P.study.value("barrier_queued", false)) {
            const auto available = ui::commandAvailability("sim_new_static", ui::commandContext(st));
            const auto displayed = ui::ribbonCommandAvailability("sim_new_static");
            if (!agentLockCheck("daemon_study_real_static_variant",
                                row && row->value("visible", false) && row->value("enabled", false) &&
                                available.visible && available.enabled && displayed.visible && displayed.enabled,
                                {{"item", row ? *row : nlohmann::json()},
                                 {"reason", available.reason ? available.reason : ""}})) return;
            // Real metadata remains non-interaction work while holding the FIFO ahead of the
            // user's real study-add. This makes the queued, not-yet-delivered phase observable.
            P.study["barrier_queued"] = true;
            st.rpc.callCoalesced("sim_caps", nlohmann::json::object(),
                [&P](const core::RpcResult& result) {
                    P.study["barrier"] = {{"ok", result.ok}, {"result", result.result},
                                          {"error", result.err}};
                }, "agentlock-static-study-barrier", 15000, 1500);
        }
        if (agentLockClick("sim_new_static_variant", row, "##Popup_")) P.step = 62;
        return;
    }
    case 62:
        if (st.rpc.busy()) return;
        P.step = 63; // The callback drained before this tick; wait for its actual presented frame.
        return;
    case 63: {
        const auto context = ui::commandContext(st);
        if (st.rpc.busy() || context.studyListPending || context.simCreationPending ||
            !context.studyFactsCurrent) return;
        const auto definition = st.simManager ? st.simManager->activeStudyDefinition() : nlohmann::json();
        const std::string selected = st.simManager ? st.simManager->activeStudyId() : "";
        nlohmann::json list, nativeDoc;
        std::string listError, docError;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", P.doc}}, list, listError, 15000);
        const bool readDoc = st.worker.call("doc_tree", {{"doc_id", P.doc}}, nativeDoc, docError, 15000);
        const auto records = list.is_object() ? list.value("studies", nlohmann::json()) : nlohmann::json();
        auto nativeModel = nativeDoc.is_object() ? nativeDoc.value("tree", nlohmann::json()) : nlohmann::json();
        auto baselineModel = P.baseline["tree"];
        if (nativeModel.is_object()) nativeModel.erase("studies");
        if (baselineModel.is_object()) baselineModel.erase("studies");
        const bool selectedRecord = records.is_array() && records.size() == 1 &&
            records[0].is_object() && records[0].value("id", std::string()) == selected &&
            records[0].value("type", std::string()) == "static";
        const int nativeRevision = list.is_object() ? list.value("revision", -1) : -1;
        const int beforeRevision = P.study["before"].value("revision", -1);
        if (!agentLockCheck("daemon_study_real_async_receipt_and_origin",
                            P.study.value("pending_observed", false) &&
                            P.study["barrier"].is_object() && P.study["barrier"].value("ok", false) &&
                            st.simManager && st.simManager->studyCount() == P.study["count"].get<int>() + 1 &&
                            !selected.empty() && definition.is_object() &&
                            definition.value("id", std::string()) == selected &&
                            definition.value("type", std::string()) == "static" &&
                            listed && selectedRecord && beforeRevision >= 0 &&
                            beforeRevision == P.study["revision"] && nativeRevision > beforeRevision &&
                            readDoc && nativeDoc.is_object() && nativeDoc.value("revision", -1) == nativeRevision &&
                            nativeDoc.value("tree", nlohmann::json()).is_object() &&
                            nativeDoc["tree"].value("studies", nlohmann::json()) == records &&
                            nativeModel.is_object() && nativeModel == baselineModel &&
                            st.docMirror.docId() == P.study["doc"] && context.activeDocId == P.doc &&
                            st.activeTab == P.study["tab"].get<int>() &&
                            st.docMirror.revision() == P.study["revision"] &&
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.activeWorkspace == AppState::Workspace::Simulate,
                            {{"pending", P.study}, {"selected_id", selected}, {"definition", definition},
                             {"native", list}, {"native_doc", nativeDoc}, {"list_error", listError},
                             {"doc_error", docError}, {"mirror_doc", st.docMirror.docId()},
                             {"mirror_revision", st.docMirror.revision()}})) return;
        P.study["receipt"] = {{"id", selected}, {"definition", definition}, {"native", list},
                              {"native_doc", nativeDoc}};
        P.study["receipt_time"] = pipingNow();
        // A newly opened auto-sized card measures while hidden on its first draw. Inspect
        // a subsequent real frame, not the still-hidden first observation.
        P.step = 65;
        return;
    }
    case 65: {
        const auto* fixture = shotItem("Fixture", false, "##sim_body");
        if (!fixture || !fixture->value("visible", false)) {
            if (pipingNow() - P.study["receipt_time"].get<double>() >= 5.0) {
                nlohmann::json items = nlohmann::json::array();
                for (const auto& item : ui::audit::observedItems())
                    if (item.value("window", std::string()).find("##sim_body") != std::string::npos)
                        items.push_back(item);
                agentLockCheck("daemon_study_real_async_id_and_presentation", false,
                               {{"receipt", P.study["receipt"]}, {"items", items}});
                return;
            }
            if (fixture) shotScrollTo("Fixture", "##sim_body", true, fixture);
            return;
        }
        const auto context = ui::commandContext(st);
        const auto definition = st.simManager ? st.simManager->activeStudyDefinition() : nlohmann::json();
        const std::string selected = st.simManager ? st.simManager->activeStudyId() : "";
        if (!agentLockCheck("daemon_study_real_async_id_and_presentation",
                            P.study.value("pending_observed", false) && st.simManager &&
                            st.simManager->studyCount() == P.study["count"].get<int>() + 1 &&
                            selected == P.study["receipt"]["id"] &&
                            definition == P.study["receipt"]["definition"] &&
                            st.docMirror.docId() == P.study["doc"] && context.activeDocId == P.doc &&
                            st.activeTab == P.study["tab"].get<int>() &&
                            st.docMirror.revision() == P.study["revision"] &&
                            st.docMirror.tree() == P.baseline["tree"] &&
                            st.activeWorkspace == AppState::Workspace::Simulate &&
                            st.simSidebarTab == 1 && fixture->value("enabled", false),
                            {{"receipt", P.study["receipt"]}, {"selected_id", selected},
                             {"definition", definition}, {"sidebar", st.simSidebarTab},
                             {"fixture", *fixture}})) return;
        P.report["daemon_static_study"] = {{"receipt", P.study["receipt"]},
                                            {"interaction", P.study}, {"fixture", *fixture}};
        P.step = 64;
        return;
    }
    default:
        P.report["ok"] = true;
        P.done = true;
        P.capture = P.dir + "/agentlock_final.png";
        return;
    }
}

bool agentLockEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_agentLock;
    if (!P.want) return false;
    ++st.frame;
    // The real release frame has submitted the study-add, but the next frame has not drained
    // its callback. Record the genuine queued state rather than inferring it from the final UI.
    if (!P.done && P.step == 61 && P.input.phase >= 3 && st.simManager &&
        P.study.is_object() && !P.study.value("pending_observed", false)) {
        const auto context = ui::commandContext(st);
        if (context.simCreationPending) {
            P.study["pending"] = {{"doc", context.activeDocId}, {"tab", st.activeTab},
                                   {"revision", st.docMirror.revision()},
                                   {"creation_pending", context.simCreationPending},
                                   {"interaction_busy", st.rpc.interactionBusy()},
                                   {"barrier_outstanding", P.study["barrier"].is_null()},
                                   {"count", st.simManager->studyCount()},
                                   {"selected_id", st.simManager->activeStudyId()}};
            P.study["pending_observed"] = context.activeDocId == P.doc &&
                st.activeTab == P.study["tab"].get<int>() &&
                st.docMirror.revision() == P.study["revision"] &&
                st.rpc.interactionBusy() && P.study["barrier"].is_null() &&
                st.simManager->studyCount() == P.study["count"].get<int>() &&
                st.simManager->activeStudyId().empty();
        }
    }
    if (P.dir.empty()) {
        const std::filesystem::path shot = screenshotPath && *screenshotPath ? screenshotPath : "";
        const char* repo = std::getenv("CHUDWARE_REPO");
        P.dir = shot.has_parent_path() ? shot.parent_path().string()
                                       : std::string(repo ? repo : ".") + "/scratch/agentlock_shots";
        std::error_code ec;
        std::filesystem::create_directories(P.dir, ec);
    }
    if (!P.capture.empty()) {
        writeBackbufferPng(P.capture.c_str(), dw, dh, P.done ? screenshotPath : nullptr);
        P.report["captures"].push_back(P.capture);
        P.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = false;
    if (P.done) {
        if (!P.conv.empty()) st.runFor(P.conv)->running.store(false);
        const std::string path = P.dir + "/agentlock_report.json";
        std::ofstream out(path, std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        std::printf("[agentlock-shot] report %s %s\n", path.c_str(), P.report.dump().c_str());
        std::fflush(stdout);
        if (P.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
        breakLoop = true;
    }
    return true;
}

// Real in-memory source edits, renderer meshes, tab caches, and PM deferral in
// either the private daemon or in-process backend. No assembly rebuild/save is
// issued after the source edits.
static struct AssemblyRefreshShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, partTab = -1, assemblyTab = -1, revision = -1;
    double started = 0, since = 0;
    std::string dir, path, original, part, assembly, feature, capture;
    nlohmann::json report;
} g_assemblyRefresh;

static bool assemblyRefreshCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& s = g_assemblyRefresh;
    s.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    std::printf("[asm-refresh] %s %s %s\n", ok ? "PASS" : "FAIL", name, evidence.dump().c_str());
    std::fflush(stdout);
    if (!ok) {
        s.failed = s.done = true;
        s.report["failure"] = {{"name", name}, {"step", s.step}};
        s.capture = s.dir + "/FAILED.png";
    }
    return ok;
}

static double assemblyRefreshLength(const std::unordered_map<uint32_t, std::array<float, 6>>& bounds) {
    if (bounds.size() != 1) return -1.0;
    const auto& b = bounds.begin()->second;
    return b[3] - b[0];
}

static std::string assemblyRefreshFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return in ? std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>())
              : std::string();
}

void assemblyRefreshTick(AppState& st) {
    auto& s = g_assemblyRefresh;
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "asm_refresh") == 0;
        if (!s.want) return;
        const char* out = std::getenv("CHUDWARE_ASM_REFRESH_OUT");
        s.dir = out && *out ? out : "scratch/asm_refresh_shots";
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        s.path = (std::filesystem::absolute(s.dir) / "source.step+").string();
        s.started = pipingNow();
        s.report = {{"scenario", "asm_refresh"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
        if (ec) { assemblyRefreshCheck("output_directory", false, {{"error", ec.message()}}); return; }
    }
    if (!s.want || s.done) return;
    if (pipingNow() - s.started > 120.0) {
        assemblyRefreshCheck("timeout", false, {{"step", s.step},
            {"active_doc", st.docMirror.docId()}, {"revision", st.docMirror.revision()},
            {"visible_length", assemblyRefreshLength(st.bodyBBoxCache)}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || st.rpc.busy() || !s.capture.empty()) return;
    if (engine::daemonMode() && !st.daemonEverConnected) return;
    auto selected = [&](const std::string& doc) {
        return st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size() &&
               st.docTabs[st.activeTab].docId == doc && st.docMirror.docId() == doc;
    };
    auto faceSelected = [&]() {
        if (st.selection.size() != 1) return false;
        const auto& hit = st.selection.items()[0].hit;
        return hit.body_id == 1 && hit.kind == render::PickKind::Face && hit.topo_id == 1;
    };
    auto visibleLength = [&]() {
        return st.hasDocMesh && st.renderer && st.renderer->bodyCount() == 1
                   ? assemblyRefreshLength(st.bodyBBoxCache) : -1.0;
    };
    auto near = [](double a, double b) { return std::fabs(a - b) < 0.01; };
    auto editSource = [&](double length) {
        nlohmann::json result;
        std::string err;
        const bool ok = st.worker.call("doc_apply_ops",
            {{"doc_id", s.part}, {"base_revision", -1}, {"with_tess", false},
             {"ops", nlohmann::json::array({{{"op", "edit_feature"}, {"id", s.feature},
                                               {"params", {{"length", length}}}}})}},
            result, err, 60000) && !result.contains("code");
        return assemblyRefreshCheck("source_edit", ok, {{"length", length}, {"error", err}});
    };
    std::string err;
    switch (s.step) {
    case 0: {
        st.activeWorkspace = AppState::Workspace::Model;
        if (!assemblyRefreshCheck("new_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        s.partTab = st.activeTab;
        s.part = st.docMirror.docId();
        const auto box = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Source box"},
                {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                            {"centered", true}}}}}}}));
        if (!assemblyRefreshCheck("build_part", box.ok && !box.aicm_path.empty(),
                                  {{"error", box.error_message}})) return;
        s.feature = box.id_map.value("$0", std::string());
        if (!assemblyRefreshCheck("load_part", !s.feature.empty() &&
                                  st.loadDocMesh(box.aicm_path, err), {{"error", err}})) return;
        nlohmann::json saved;
        if (!assemblyRefreshCheck("save_initial_source",
                st.worker.call("doc_save", {{"doc_id", s.part}, {"path", s.path}}, saved, err, 60000) &&
                !saved.contains("code"), {{"error", err}})) return;
        st.docTabs[s.partTab].path = s.path;
        s.original = assemblyRefreshFile(s.path);
        if (!assemblyRefreshCheck("source_file_exists", !s.original.empty(), {{"path", s.path}})) return;
        if (!assemblyRefreshCheck("new_assembly", st.docMirror.newAssembly(st.worker, err),
                                  {{"error", err}})) return;
        st.clearViewportForNewDoc();
        st.addDocTab(true);
        s.assemblyTab = st.activeTab;
        s.assembly = st.docMirror.docId();
        const auto inserted = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", s.path}}}, {"fixed", true}}
        }));
        if (!assemblyRefreshCheck("insert_component", inserted.ok && !inserted.aicm_path.empty(),
                                  {{"error", inserted.error_message}})) return;
        if (!assemblyRefreshCheck("baseline_mesh", st.loadDocMesh(inserted.aicm_path, err) &&
                                  near(visibleLength(), 10.0), {{"error", err},
                                  {"length", visibleLength()}})) return;
        s.revision = st.docMirror.revision();
        render::PickHit hit;
        hit.body_id = 1; hit.kind = render::PickKind::Face; hit.topo_id = 1;
        st.selection.selectOne(hit);
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        s.capture = s.dir + "/01_initial.png";
        ++s.step; return;
    }
    case 1:
        if (!editSource(20.0)) return;
        ++s.step; return;
    case 2:
        if (!selected(s.assembly) || st.docMirror.revision() <= s.revision ||
            !near(visibleLength(), 20.0)) return;
        if (!assemblyRefreshCheck("active_push_mesh_and_selection",
                faceSelected() && st.activeTab == s.assemblyTab,
                {{"length", visibleLength()}, {"revision", st.docMirror.revision()},
                 {"selection", st.selection.size()}})) return;
        s.revision = st.docMirror.revision();
        s.capture = s.dir + "/02_active_push.png";
        ++s.step; return;
    case 3: {
        if (selected(s.assembly)) { st.switchToTab(s.partTab); return; }
        if (!selected(s.part)) return;
        // The first edit came from a background raw source call. Resync the
        // source mirror before simulating the user's next edit, never the assembly.
        if (!assemblyRefreshCheck("source_resync", st.docMirror.resync(st.worker), {})) return;
        const auto changed = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", s.feature}, {"params", {{"length", 30.0}}}}
        }));
        if (!assemblyRefreshCheck("human_source_edit", changed.ok && !changed.aicm_path.empty() &&
                                  st.loadDocMesh(changed.aicm_path, err), {{"error", err}})) return;
        render::PickHit hit;
        hit.body_id = 1; hit.kind = render::PickKind::Face; hit.topo_id = 1;
        st.selection.selectOne(hit);
        ++s.step; return;
    }
    case 4: {
        const auto& tab = st.docTabs[s.assemblyTab];
        if (!tab.session || !tab.session->cachedDocMesh || tab.meshCacheInvalidated ||
            tab.session->cachedRevision <= s.revision ||
            !near(assemblyRefreshLength(tab.session->cachedDocMesh->bodyBBoxCache), 30.0)) return;
        if (!assemblyRefreshCheck("background_push_does_not_select_assembly",
                selected(s.part) && faceSelected() && near(visibleLength(), 30.0),
                {{"active_doc", st.docMirror.docId()}, {"part_length", visibleLength()},
                 {"cached_length", assemblyRefreshLength(tab.session->cachedDocMesh->bodyBBoxCache)}})) return;
        s.revision = tab.session->cachedRevision;
        st.switchToTab(s.assemblyTab);
        ++s.step; return;
    }
    case 5:
        if (!selected(s.assembly) || !near(visibleLength(), 30.0)) return;
        if (!assemblyRefreshCheck("cached_switch_mesh_and_selection", faceSelected(),
                                  {{"length", visibleLength()}, {"selection", st.selection.size()}})) return;
        s.capture = s.dir + "/03_background_switch.png";
        st.propertyManager->openGuest(st, "Assembly edit", "mate",
            [](AppState&) {}, [](AppState&) {}, [](AppState&) {});
        if (!assemblyRefreshCheck("editor_open", st.propertyManager->active(), {})) return;
        if (!editSource(40.0)) return;
        s.since = pipingNow();
        ++s.step; return;
    case 6:
        if (pipingNow() - s.since < 0.5) return;
        if (!assemblyRefreshCheck("active_edit_defers_push",
                selected(s.assembly) && st.propertyManager->active() &&
                st.docMirror.revision() == s.revision && near(visibleLength(), 30.0),
                {{"length", visibleLength()}, {"revision", st.docMirror.revision()}})) return;
        st.switchToTab(s.partTab);
        if (!editSource(45.0)) return;
        s.since = pipingNow();
        ++s.step; return;
    case 7:
        if (pipingNow() - s.since < 0.5 || !selected(s.part)) return;
        st.switchToTab(s.assemblyTab);
        ++s.step; return;
    case 8:
        if (!selected(s.assembly)) return;
        if (!assemblyRefreshCheck("parked_edit_defers_push",
                st.propertyManager->active() && st.docMirror.revision() == s.revision &&
                near(visibleLength(), 30.0),
                {{"length", visibleLength()}, {"revision", st.docMirror.revision()}})) return;
        st.propertyManager->closeGuest();
        ++s.step; return;
    case 9:
        if (!selected(s.assembly) || st.docMirror.revision() <= s.revision ||
            !near(visibleLength(), 45.0)) return;
        if (!assemblyRefreshCheck("deferred_latest_mesh", faceSelected(),
                {{"length", visibleLength()}, {"revision", st.docMirror.revision()},
                 {"selection", st.selection.size()}})) return;
        if (!assemblyRefreshCheck("source_never_saved_after_edits",
                assemblyRefreshFile(s.path) == s.original, {{"path", s.path}})) return;
        s.report["ok"] = true;
        s.done = true;
        s.capture = s.dir + "/04_deferred.png";
        return;
    }
}

bool assemblyRefreshEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& done) {
    auto& s = g_assemblyRefresh;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty()) {
        if (!writeBackbufferPng(s.capture.c_str(), dw, dh, s.done ? screenshotPath : nullptr))
            s.failed = true;
        s.report["captures"].push_back(s.capture);
        s.capture.clear();
    }
    swapScenarioFrame(st.win);
    done = s.done;
    if (done) {
        s.report["ok"] = !s.failed;
        s.report["seconds"] = pipingNow() - s.started;
        std::ofstream out(s.dir + "/report.json", std::ios::trunc);
        out << s.report.dump(2) << '\n';
        out.close();
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}
// CHUDWARE_SHOT=agent_live: real turns with a signed-in provider, typed and sent through the
// composer, for checking the agent in the real window before a release. CHUDWARE_LIVE_TURNS names
// a JSON file {"provider", "model", "turns": [{"prompt", "stop_after"?}]}; stop_after presses
// Stop that many seconds into the turn. CHUDWARE_LIVE_OUT receives a capture per turn and
// report.json. Run it with its own home and CHUDWARE_SESSIONS_DIR.
static struct AgentLiveShot {
    bool init = false, want = false, done = false;
    int step = 0, settle = 0;
    size_t turn = 0;
    double started = 0, sent = 0, stopped = 0;
    std::string dir, capture;
    SceneShotInput input;
    nlohmann::json plan, report;
} g_agentLive;

void agentLiveTick(AppState& st) {
    auto& s = g_agentLive;
    auto fail = [&](const std::string& why) {
        s.report["ok"] = false;
        s.report["failure"] = why;
        s.capture = s.dir + "/FAILED.png";
        s.done = true;
    };
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "agent_live") == 0;
        if (!s.want) return;
        st.starterTried = true;
        s.started = pipingNow();
        const char* turns = std::getenv("CHUDWARE_LIVE_TURNS");
        const char* out = std::getenv("CHUDWARE_LIVE_OUT");
        s.dir = out && *out ? out : ".";
        s.report = {{"ok", true}, {"turns", nlohmann::json::array()}};
        std::ifstream in(turns ? turns : "");
        s.plan = nlohmann::json::parse(in, nullptr, false);
        if (!s.plan.is_object() || !s.plan.contains("turns")) return fail("CHUDWARE_LIVE_TURNS is not a plan");
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    if (pipingNow() - std::max(s.started, s.sent) > 900) return fail("timeout");
    if (!st.workerStarted || st.workerBootPending || !st.startupPhase.empty() ||
        !st.daemonEverConnected || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    auto clickItem = [&](const char* label) {
        if (!s.input.phase) {
            const nlohmann::json* found = nullptr;
            for (const auto& item : ui::audit::observedItems())
                if (item.value("label", std::string()).find(label) == 0 && item.value("visible", false))
                    found = &item;
            if (!found) return false;
            s.input.point = shotPoint(*found);
        }
        return s.input.click(s.input.point);
    };
    const auto& turn = s.plan["turns"][s.turn];
    switch (s.step) {
    case 0:
        st.settings.ompProvider = s.plan.value("provider", std::string());
        std::snprintf(st.settings.model, sizeof(st.settings.model), "%s",
                      s.plan.value("model", std::string()).c_str());
        st.settings.composerFollowRoles = false;
        st.settings.copilotMode = st.aiInteraction = (int)CopilotMode::Agent;
        ui::composerSetText(st, turn.at("prompt").get<std::string>());
        s.step = 1; s.settle = 100;
        return;
    case 1:
        if (clickItem("##aiprompt")) s.step = 2;
        return;
    case 2:
        if (s.input.key(ImGuiKey_Enter)) { s.sent = pipingNow(); s.stopped = 0; s.step = 3; s.settle = 30; }
        return;
    case 3: {
        const double wait = turn.value("stop_after", 0.0);
        if (wait > 0 && s.stopped == 0 && pipingNow() - s.sent > wait) {
            if (clickItem("##cp_sendstop")) s.stopped = pipingNow();
            return;
        }
        const auto job = st.activeRun();
        if (st.chat.empty() || st.chat.back().fromUser || st.chat.back().running ||
            job->running.load() || job->ready.load() || st.rpc.busy() || st.rebuildsInFlight) return;
        const ChatMsg& m = st.chat.back();
        nlohmann::json bad = nlohmann::json::array();
        for (const auto& row : m.activity)
            if (row.status == "fail" || row.status == "failed")
                bad.push_back({{"title", row.title}, {"reason", row.reason}});
        nlohmann::json features = nlohmann::json::array();
        const auto tree = st.docMirror.hasDoc() ? st.docMirror.tree() : nlohmann::json::object();
        for (const auto& f : tree.value("features", nlohmann::json::array()))
            features.push_back(f.value("name", std::string()));
        s.report["turns"].push_back({{"prompt", turn["prompt"]}, {"text", m.text},
            {"error_kind", m.errKind}, {"error", m.errorHuman}, {"rows", m.activity.size()},
            {"failed_rows", bad}, {"seconds", pipingNow() - s.sent},
            {"seconds_after_stop", s.stopped > 0 ? pipingNow() - s.stopped : 0.0},
            {"document_open", st.docMirror.hasDoc()}, {"mesh", st.hasDocMesh}, {"features", features}});
        if (m.errKind != ERR_NONE && s.stopped == 0) s.report["ok"] = false;
        s.capture = s.dir + "/turn" + std::to_string(s.turn + 1) + ".png";
        s.step = 0; s.settle = 30;
        if (++s.turn == s.plan["turns"].size()) s.done = true;
        return;
    }
    }
}

bool agentLiveEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& s = g_agentLive;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty()) {
        writeBackbufferPng(s.capture.c_str(), dw, dh, s.done ? screenshotPath : nullptr);
        s.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = s.done;
    if (s.done) std::ofstream(s.dir + "/report.json", std::ios::trunc) << s.report.dump(2) << '\n';
    return true;
}

// A private local model fixture drives the actual composer, worker and native daemon. The
// fixture validates its own tool results and retained OMP journal; this scenario observes the
// GUI's transcript, presentation, selected tab and rendered native document.
static struct OmpGuiShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0, settle = 0;
    double started = 0;
    std::string dir, capture, conv, doc, firstRun;
    size_t baseMessages = 0;
    std::set<std::string> initialDocs;
    SceneShotInput input;
    nlohmann::json report;
} g_ompGui;

static bool ompGuiCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& s = g_ompGui;
    s.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) {
        s.failed = s.done = true;
        s.report["failure"] = {{"name", name}, {"step", s.step}, {"evidence", evidence}};
        if (!s.dir.empty()) s.capture = s.dir + "/FAILED.png";
    }
    return ok;
}

void ompGuiTick(AppState& st) {
    auto& s = g_ompGui;
    static const char* prompts[] = {
        "Fixture GUI turn one: create and present a generic box.",
        "Fixture GUI turn two: retain the previous box and conversation."
    };
    static const char* replies[] = {
        "Fixture GUI box created and presented.",
        "Fixture GUI second turn retained the previous journal."
    };
    if (!s.init) {
        s.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        s.want = st.shot && mode && std::strcmp(mode, "omp_gui") == 0;
        if (!s.want) return;
        // Screenshot runs skip the automatic starter document; start this conversation empty.
        st.starterTried = true;
        const char* out = std::getenv("CHUDWARE_OMP_GUI_OUT");
        s.report = {{"scenario", "omp_gui"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
        s.started = pipingNow();
        if (!out || !*out) {
            ompGuiCheck("private_output_required", false, {{"env", "CHUDWARE_OMP_GUI_OUT"}});
            return;
        }
        s.dir = out;
        std::error_code ec;
        std::filesystem::create_directories(s.dir, ec);
        if (ec) { ompGuiCheck("output_directory", false, {{"error", ec.message()}}); return; }
    }
    if (!s.want || s.done) return;
    ui::audit::observedItems();
    if (pipingNow() - s.started > 300) {
        ompGuiCheck("timeout", false, {{"step", s.step}, {"messages", st.chat.size()},
                                      {"conversation", st.activeConvId()}});
        return;
    }
    if (!st.workerStarted || st.workerBootPending || !st.startupPhase.empty() ||
        !st.daemonEverConnected || st.frame < 5 || !s.capture.empty()) return;
    if (s.settle > 0) { --s.settle; return; }
    auto next = [&](int step, int settle = 6) { s.step = step; s.settle = settle; };
    auto promptItem = [&]() -> const nlohmann::json* {
        for (const auto& item : ui::audit::observedItems())
            if (item.value("label", std::string()).find("##aiprompt") == 0 &&
                item.value("visible", false) && item.value("enabled", true)) return &item;
        return nullptr;
    };
    auto fixtureEvents = [&]() {
        nlohmann::json events = nlohmann::json::array();
        std::ifstream in(std::filesystem::path(s.dir).parent_path() / "events.jsonl");
        std::string line;
        while (std::getline(in, line)) {
            const auto event = nlohmann::json::parse(line, nullptr, false);
            if (event.is_object()) events.push_back(event);
        }
        return events;
    };
    auto runEvidence = [&](int turn) {
        nlohmann::json rows = nlohmann::json::array();
        const ChatMsg& m = st.chat[s.baseMessages + turn * 2 + 1];
        bool clean = m.errKind == ERR_NONE && !m.resultPartial;
        int tools = 0;
        for (const auto& row : m.activity) {
            rows.push_back({{"kind", row.rowKind}, {"title", row.title},
                            {"status", row.status}, {"detail", row.detail}, {"reason", row.reason}});
            if (row.status == "fail" || row.status == "failed") clean = false;
            if (row.rowKind == 3) ++tools;
        }
        auto job = st.activeRun();
        std::string run, error, reason;
        {
            std::lock_guard<std::mutex> lock(job->mtx);
            run = job->runId; error = job->error; reason = job->stopReason;
        }
        nlohmann::json evidence = {{"run_id", run}, {"session_id", s.conv},
            {"text", m.text}, {"error_kind", m.errKind}, {"error", error},
            {"error_human", m.errorHuman}, {"error_full", m.errorFull},
            {"stop_reason", reason}, {"tool_rows", tools}, {"activity", rows}};
        s.report["turns"].push_back(evidence);
        clean = clean && error.empty() && !run.empty() && m.text == replies[turn] &&
                st.chat[s.baseMessages + turn * 2].fromUser &&
                st.chat[s.baseMessages + turn * 2].text == prompts[turn] &&
                st.activeConvId() == s.conv;
        if (turn == 0) { s.firstRun = run; clean = clean && tools > 0; }
        else clean = clean && run != s.firstRun;
        return ompGuiCheck(turn == 0 ? "first_turn_settled" : "second_turn_settled", clean, evidence);
    };
    auto tabIndex = [&]() {
        for (int i = 0; i < (int)st.docTabs.size(); ++i)
            if (st.docTabs[i].docId == s.doc) return i;
        return -1;
    };
    switch (s.step) {
    case 0:
        st.activeWorkspace = AppState::Workspace::AI;
        if (!ompGuiCheck("native_daemon_required", engine::daemonMode(), {})) return;
        glfwSetWindowSize(st.win, 1440, 1000);
        st.settings.ompProvider = "fixture-local";
        std::snprintf(st.settings.model, sizeof(st.settings.model), "%s", "fixture-box-model");
        st.settings.composerFollowRoles = false;
        st.settings.copilotMode = st.aiInteraction = (int)CopilotMode::Agent;
        s.conv = st.activeConvId();
        s.baseMessages = st.chat.size();
        for (const auto& tab : st.docTabs) s.initialDocs.insert(tab.docId);
        s.report["provider"] = "fixture-local";
        s.report["model"] = "fixture-box-model";
        s.report["conversation_id"] = s.conv;
        s.report["turns"] = nlohmann::json::array();
        if (!ompGuiCheck("private_fresh_conversation", !s.conv.empty() && s.baseMessages == 0,
                         {{"conversation", s.conv}, {"messages", s.baseMessages}})) return;
        ui::composerSetText(st, prompts[0]);
        next(1, 100);
        return;
    case 1:
    case 7: {
        if (!s.input.phase) {
            const auto* item = promptItem();
            if (!item) return;
            s.input.point = shotPoint(*item);
        }
        if (s.input.click(s.input.point)) next(s.step == 1 ? 2 : 8);
        return;
    }
    case 2:
    case 8:
        if (s.input.key(ImGuiKey_Enter)) next(s.step == 2 ? 3 : 9);
        return;
    case 3:
    case 9: {
        const int turn = s.step == 3 ? 0 : 1;
        const size_t need = s.baseMessages + (turn + 1) * 2;
        const auto job = st.activeRun();
        if (st.chat.size() < need || job->running.load() || job->ready.load() ||
            st.chat[need - 1].running) return;
        if (!runEvidence(turn)) return;
        s.capture = s.dir + (turn == 0 ? "/01_first_turn.png" : "/03_second_turn.png");
        next(turn == 0 ? 4 : 10, 12);
        return;
    }
    case 4: {
        std::vector<std::string> added;
        for (const auto& tab : st.docTabs)
            if (!s.initialDocs.count(tab.docId)) added.push_back(tab.docId);
        if (added.empty()) return;
        const auto events = fixtureEvents();
        nlohmann::json outcomes = nlohmann::json::array();
        std::set<std::string> calls;
        std::string presented;
        bool successful = true;
        for (const auto& e : events) {
            if (e.value("event", std::string()) != "tool_result") continue;
            const std::string id = e.value("call_id", std::string());
            const auto result = e.value("result", nlohmann::json::object());
            calls.insert(id);
            outcomes.push_back({{"call_id", id}, {"result", result}});
            successful = successful && result.is_object() && result.value("ok", false);
            if (id == "gui_show" && result.value("presented", false))
                presented = result.value("doc_id", std::string());
        }
        for (const char* id : {"gui_discover", "gui_enable", "gui_new", "gui_add", "gui_measure", "gui_show"})
            successful = successful && calls.count(id) == 1;
        s.report["fixture_tool_outcomes"] = outcomes;
        if (!ompGuiCheck("only_presented_document_opened",
                         successful && added.size() == 1 && !presented.empty() && added[0] == presented,
                         {{"new_documents", added}, {"presented_document", presented},
                          {"tool_outcomes", outcomes}})) return;
        s.doc = presented;
        s.report["doc_id"] = s.doc;
        st.activeWorkspace = AppState::Workspace::Model;
        st.shotWorkspacePin = -1;
        next(5);
        return;
    }
    case 5: {
        const int idx = tabIndex();
        if (idx < 0) return;
        if (!s.input.phase) {
            const nlohmann::json* target = nullptr;
            for (const auto& item : ui::audit::observedItems()) {
                if (item.value("label", std::string()) != "##tab" || !item.value("visible", false)) continue;
                auto* window = ImGui::FindWindowByName(item.value("window", std::string()).c_str());
                if (!window) continue;
                const ImGuiID scope = ImHashData(&idx, sizeof(idx), window->ID);
                if (item.value("id", ImGuiID(0)) == ImHashStr("##tab", 0, scope)) { target = &item; break; }
            }
            if (!target) return;
            s.input.point = shotPoint(*target);
        }
        if (s.input.click(s.input.point)) next(6, 12);
        return;
    }
    case 6: {
        if (tabIndex() != st.activeTab || st.docMirror.docId() != s.doc || !st.hasDocMesh ||
            st.rpc.busy() || st.rebuildsInFlight) return;
        const auto tree = st.docMirror.tree();
        nlohmann::json bbox; std::string error;
        const bool called = st.worker.call("doc_bbox", {{"doc_id", s.doc}}, bbox, error, 60000);
        bool dimensions = called && bbox.contains("min") && bbox.contains("max") &&
                          bbox["min"].is_array() && bbox["max"].is_array() &&
                          bbox["min"].size() == 3 && bbox["max"].size() == 3;
        if (dimensions) {
            const double expected[] = {40, 30, 20};
            for (int i = 0; i < 3; ++i)
                dimensions = dimensions && bbox["min"][i].is_number() && bbox["max"][i].is_number() &&
                    std::fabs(bbox["max"][i].get<double>() - bbox["min"][i].get<double>() - expected[i]) < 0.05;
        }
        bool feature = false;
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& f : tree["features"])
                if (f.is_object() && f.value("name", std::string()) == "Block") feature = true;
        if (!ompGuiCheck("selected_native_mesh_and_feature", dimensions && feature,
                         {{"doc_id", s.doc}, {"mesh", st.hasDocMesh}, {"tree", tree},
                          {"bbox", bbox}, {"error", error}})) return;
        s.capture = s.dir + "/02_presented_box.png";
        ui::composerSetText(st, prompts[1]);
        next(7, 12);
        return;
    }
    case 10:
        {
            const auto events = fixtureEvents();
            bool retained = false;
            for (const auto& e : events)
                if (e.value("event", std::string()) == "journal_retained" &&
                    e.value("doc_id", std::string()) == s.doc &&
                    std::fabs(e.value("volume_mm3", 0.0) - 24000.0) < 0.01) retained = true;
            if (!ompGuiCheck("fixture_confirmed_same_journal", retained, {{"events", events}})) return;
        }
        if (!ompGuiCheck("second_turn_keeps_document_selected",
                         st.activeConvId() == s.conv && tabIndex() == st.activeTab &&
                         st.docMirror.docId() == s.doc && st.hasDocMesh,
                         {{"conversation", st.activeConvId()}, {"document", st.docMirror.docId()},
                          {"mesh", st.hasDocMesh}})) return;
        s.report["ok"] = true;
        s.done = true;
        s.capture = s.dir + "/04_final.png";
        return;
    }
}

bool ompGuiEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& s = g_ompGui;
    if (!s.want) return false;
    ++st.frame;
    if (!s.capture.empty()) {
        writeBackbufferPng(s.capture.c_str(), dw, dh, s.done ? screenshotPath : nullptr);
        s.report["captures"].push_back(s.capture);
        s.capture.clear();
    }
    swapScenarioFrame(st.win);
    breakLoop = s.done;
    if (s.done) {
        s.report["seconds"] = pipingNow() - s.started;
        std::ofstream out(s.dir.empty() ? "/dev/null" : s.dir + "/report.json", std::ios::trunc);
        out << s.report.dump(2) << '\n';
        out.close();
        std::printf("[omp-gui-shot] %s\n", s.report.dump().c_str());
        std::fflush(stdout);
        if (s.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

// Real hostd presentation policy: a second MCP seat authors two documents,
// presents one, and leaves the other hidden until the user opens its saved file.
struct PresentationShot {
    bool init = false, want = false, done = false, failed = false;
    int step = 0;
    double started = 0.0, since = 0.0;
    std::string dir, capture, user, hidden, shown, path, shownPath, dismissed, dismissedPath;
    long hiddenRevision = 0, shownRevision = 0, diskRevision = 0;
    size_t diskTabCount = 0;
    nlohmann::json report;
#ifndef __EMSCRIPTEN__
    std::unique_ptr<chudware_ipc::EngineClient> foreign;
#endif
};
static PresentationShot g_presentation;

static bool presentationCheck(const char* name, bool ok, const nlohmann::json& evidence) {
    auto& P = g_presentation;
    P.report["checks"].push_back({{"name", name}, {"ok", ok}, {"evidence", evidence}});
    if (!ok) {
        P.failed = P.done = true;
        P.report["failure"] = name;
        P.capture = P.dir + "/failed.png";
    }
    return ok;
}

void presentationTick(AppState& st) {
    auto& P = g_presentation;
    if (!P.init) {
        P.init = true;
        const char* mode = std::getenv("CHUDWARE_SHOT");
        P.want = st.shot && mode && std::strcmp(mode, "presentation") == 0;
        if (!P.want) return;
        const char* repo = std::getenv("CHUDWARE_REPO");
        P.dir = std::string(repo ? repo : ".") + "/scratch/presentation_shots";
        std::error_code ec;
        std::filesystem::create_directories(P.dir, ec);
        P.path = P.dir + "/hidden.step+";
        P.shownPath = P.dir + "/shown.step+";
        P.dismissedPath = P.dir + "/dismissed.step+";
        P.started = pipingNow();
        P.report = {{"scenario", "presentation"}, {"ok", false},
                    {"checks", nlohmann::json::array()}, {"captures", nlohmann::json::array()}};
    }
    if (!P.want || P.done) return;
    if (pipingNow() - P.started > 120.0) {
        presentationCheck("timeout", false, {{"step", P.step}}); return;
    }
    if (!st.workerStarted || st.frame < 5 || !st.daemonEverConnected) return;
#ifdef __EMSCRIPTEN__
    presentationCheck("native_daemon_required", false, {}); return;
#else
    auto tab = [&](const std::string& id) {
        for (int i = 0; i < (int)st.docTabs.size(); ++i)
            if (st.docTabs[i].docId == id) return i;
        return -1;
    };
    auto tabCount = [&](const std::string& id) {
        int count = 0;
        for (const auto& t : st.docTabs) if (t.docId == id) ++count;
        return count;
    };
    auto active = [&]() {
        return st.activeTab >= 0 && st.activeTab < (int)st.docTabs.size()
            ? st.docTabs[st.activeTab].docId : std::string();
    };
    auto call = [&](const char* method, const nlohmann::json& params, nlohmann::json& result) {
        std::string err;
        const bool ok = P.foreign->call(method, params, result, err, 30000) &&
                        result.is_object() && !result.contains("code");
        return presentationCheck(method, ok, {{"error", err}, {"result", result}});
    };
    auto box = [](const char* name) {
        return nlohmann::json::array({{{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", name},
            {"params", {{"length", {{"value", 30.0}, {"expr", nullptr}}},
                        {"width", {{"value", 20.0}, {"expr", nullptr}}},
                        {"height", {{"value", 8.0}, {"expr", nullptr}}},
                        {"centered", true}}}}}}});
    };
    nlohmann::json r;
    switch (P.step) {
    case 0: {
        if (!presentationCheck("daemon_required", engine::daemonMode(), {})) return;
        std::string err;
        if (!presentationCheck("user_part", st.docMirror.newPart(st.worker, err), {{"error", err}})) return;
        st.addDocTab(false);
        P.user = st.docMirror.docId();
        auto userOps = st.docMirror.applyOps(st.worker, box("User content"));
        if (!presentationCheck("user_content", userOps.ok, {{"error", userOps.error_message}})) return;
        if (!userOps.aicm_path.empty()) { std::string le; st.loadDocMesh(userOps.aicm_path, le); }
        P.foreign = std::make_unique<chudware_ipc::EngineClient>();
        chudware_ipc::EngineClient::Options opts;
        opts.clientKind = "mcp"; opts.allowSpawn = false;
        if (!presentationCheck("foreign_connect", P.foreign->connectOrSpawn(opts, err), {{"error", err}})) return;
        if (!call("doc_new", {{"kind", "part"}, {"name", "Hidden working part"}}, r)) return;
        P.hidden = r.value("doc_id", std::string());
        if (!call("doc_apply_ops", {{"doc_id", P.hidden}, {"base_revision", r.value("revision", 0)},
                                    {"ops", box("Hidden block")}}, r)) return;
        P.hiddenRevision = r.value("revision", 0L);
        if (!call("doc_save", {{"doc_id", P.hidden}, {"path", P.path}}, r)) return;
        if (!call("doc_apply_ops", {{"doc_id", P.hidden}, {"base_revision", P.hiddenRevision},
                                    {"ops", nlohmann::json::array({agentLockSketchOp("Unsaved hidden edit")})}}, r)) return;
        P.hiddenRevision = r.value("revision", 0L);
        if (!call("doc_new", {{"kind", "part"}, {"name", "Presented part"}}, r)) return;
        P.shown = r.value("doc_id", std::string());
        if (!call("doc_apply_ops", {{"doc_id", P.shown}, {"base_revision", r.value("revision", 0)},
                                    {"ops", box("Presented block")}}, r)) return;
        P.shownRevision = r.value("revision", 0L);
        if (!call("doc_save", {{"doc_id", P.shown}, {"path", P.shownPath}}, r)) return;
        if (!call("doc_apply_ops", {{"doc_id", P.shown}, {"base_revision", P.shownRevision},
                                    {"ops", nlohmann::json::array({agentLockSketchOp("Unsaved shown edit")})}}, r)) return;
        P.shownRevision = r.value("revision", 0L);
        P.since = pipingNow(); ++P.step; return;
    }
    case 1:
        if (pipingNow() - P.since < 1.0) return;
        // An AI edit presents its document by itself and only the newest part stays open: the
        // part edited last opens, the one before it does not. The viewport follows the AI's part
        // unless the user's own tab holds unsaved edits.
        if (tab(P.shown) < 0 && pipingNow() - P.since < 30.0) return;
        {
            const int userTab = tab(P.user);
            const bool userDirty = userTab >= 0 && st.docTabs[userTab].dirty;
            if (!presentationCheck("latest_ai_part_opens_and_the_older_one_is_not_kept",
                                   tab(P.shown) >= 0 && tab(P.hidden) < 0 &&
                                   active() == (userDirty ? P.user : P.shown),
                                   {{"hidden_tab", tab(P.hidden)}, {"shown_tab", tab(P.shown)},
                                    {"active", active()}, {"user_dirty", userDirty}})) return;
        }
        if (!call("doc_present", {{"doc_id", P.shown}}, r)) return;
        ++P.step; return;
    case 2:
        if (tab(P.shown) < 0) return;
        if (!presentationCheck("presentation_reveals_only_selected",
                               tab(P.hidden) < 0 && (active() == P.user || active() == P.shown),
                               {{"shown_tab", tab(P.shown)}, {"hidden_tab", tab(P.hidden)}, {"active", active()}})) return;
        if (!presentationCheck("open_presented_started", ui::featureTreeOpenPath(st, P.shownPath),
                               {{"path", P.shownPath}})) return;
        ++P.step; return;
    case 3:
        if (tab(P.shown) < 0 || active() != P.shown) return;
        if (!presentationCheck("presented_open_keeps_agent_work_clean",
                               tabCount(P.shown) == 1 && st.docTabs[tab(P.shown)].path == P.shownPath &&
                               !st.docTabs[tab(P.shown)].dirty,
                               {{"count", tabCount(P.shown)}, {"path", st.docTabs[tab(P.shown)].path},
                                {"dirty", st.docTabs[tab(P.shown)].dirty}})) return;
        if (!call("doc_list", nlohmann::json::object(), r)) return;
        {
            bool guiWriter = false;
            for (const auto& doc : r["docs"])
                if (doc.value("doc_id", std::string()) == P.shown)
                    guiWriter = doc.value("other_writer", false);
            if (!presentationCheck("presented_open_attaches_rw", guiWriter, {{"docs", r["docs"]}})) return;
        }
        if (!call("detach_doc", {{"doc_id", P.shown}}, r)) return;
        P.since = pipingNow(); ++P.step; return;
    case 4:
        if (pipingNow() - P.since < 1.0) return;
        if (!presentationCheck("opened_view_survives_writer_detach",
                               tab(P.shown) >= 0 && active() == P.shown &&
                               !st.docTabs[tab(P.shown)].dirty,
                               {{"active", active()}, {"shown_tab", tab(P.shown)}})) return;
        st.switchToTab(tab(P.user));
        if (!presentationCheck("concurrent_open_started", ui::featureTreeOpenPath(st, P.path) &&
                               ui::featureTreeOpenPath(st, P.path), {{"path", P.path}})) return;
        if (!call("doc_present", {{"doc_id", P.hidden}}, r)) return;
        ++P.step; return;
    case 5:
        if (active() != P.hidden || st.docMirror.docId() != P.hidden || st.rpc.busy()) return;
        if (!presentationCheck("concurrent_open_and_presentation_deduplicate",
                               tabCount(P.hidden) == 1 && !st.docTabs[tab(P.hidden)].dirty,
                               {{"count", tabCount(P.hidden)}, {"dirty", st.docTabs[tab(P.hidden)].dirty},
                                {"doc_id", active()}})) return;
        if (!call("doc_apply_ops", {{"doc_id", P.hidden}, {"base_revision", P.hiddenRevision},
                                    {"ops", nlohmann::json::array({agentLockSketchOp("Agent live edit")})}}, r)) return;
        P.hiddenRevision = r.value("revision", 0L);
        ++P.step; return;
    case 6: {
        if (st.docMirror.revision() < P.hiddenRevision) return;
        bool featureFound = false;
        const auto& tree = st.docMirror.tree();
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& feature : tree["features"])
                if (feature.is_object() && feature.value("name", std::string()) == "Agent live edit")
                    featureFound = true;
        if (!presentationCheck("manual_open_stays_selected_and_live", active() == P.hidden &&
                               st.docMirror.docId() == P.hidden && st.docMirror.revision() >= P.hiddenRevision &&
                               tab(P.hidden) >= 0 && !st.docTabs[tab(P.hidden)].dirty && featureFound,
                               {{"active", active()}, {"revision", st.docMirror.revision()},
                                {"expected_revision", P.hiddenRevision}, {"feature_found", featureFound},
                                {"dirty", tab(P.hidden) >= 0 && st.docTabs[tab(P.hidden)].dirty}})) return;
        P.diskRevision = st.docMirror.revision();
        P.diskTabCount = st.docTabs.size();
        if (!call("doc_new", {{"kind", "part"}, {"name", "Disk replacement"}}, r)) return;
        const std::string replacement = r.value("doc_id", std::string());
        if (!call("doc_apply_ops", {{"doc_id", replacement}, {"base_revision", r.value("revision", 0)},
                                    {"ops", box("Disk replacement block")}}, r)) return;
        const std::string replacementPath = P.dir + "/replacement.step+";
        if (!call("doc_save", {{"doc_id", replacement}, {"path", replacementPath}}, r)) return;
        std::error_code ec;
        std::filesystem::rename(replacementPath, P.path, ec);
        if (!presentationCheck("external_disk_rewrite_started", !ec,
                               {{"path", P.path}, {"error", ec.message()}})) return;
        ++P.step; return;
    }
    case 7: {
        const auto& tree = st.docMirror.tree();
        bool replacementFound = tree.value("name", std::string()) == "Disk replacement";
        if (tree.contains("features") && tree["features"].is_array())
            for (const auto& feature : tree["features"])
                if (feature.is_object() && feature.value("name", std::string()) == "Disk replacement block")
                    replacementFound = true;
        if (st.docMirror.docId() != P.hidden || st.docMirror.revision() <= P.diskRevision ||
            !replacementFound) return;
        if (!presentationCheck("external_disk_rewrite_reloads_open_tab",
                               active() == P.hidden && tab(P.hidden) >= 0 &&
                               tabCount(P.hidden) == 1 && st.docTabs.size() == P.diskTabCount &&
                               !st.docTabs[tab(P.hidden)].dirty && st.hasDocMesh,
                               {{"active", active()}, {"doc_id", st.docMirror.docId()},
                                {"revision", st.docMirror.revision()}, {"previous_revision", P.diskRevision},
                                {"feature_found", replacementFound}, {"count", tabCount(P.hidden)},
                                {"tabs", st.docTabs.size()}, {"previous_tabs", P.diskTabCount},
                                {"dirty", tab(P.hidden) >= 0 && st.docTabs[tab(P.hidden)].dirty},
                                {"mesh", st.hasDocMesh}})) return;
        if (!call("doc_new", {{"kind", "part"}, {"name", "Dismissed part"}}, r)) return;
        P.dismissed = r.value("doc_id", std::string());
        if (!call("doc_apply_ops", {{"doc_id", P.dismissed}, {"base_revision", r.value("revision", 0)},
                                    {"ops", box("Dismissed block")}}, r)) return;
        if (!call("doc_save", {{"doc_id", P.dismissed}, {"path", P.dismissedPath}}, r)) return;
        if (!call("doc_present", {{"doc_id", P.dismissed}}, r)) return;
        ++P.step; return;
    }
    case 8:
        if (tab(P.dismissed) < 0) return;
        st.closeDocTab(tab(P.dismissed));
        if (!call("doc_present", {{"doc_id", P.dismissed}}, r)) return;
        P.since = pipingNow(); ++P.step; return;
    case 9:
        if (pipingNow() - P.since < 1.0) return;
        if (!presentationCheck("dismissed_presentation_stays_closed",
                               tab(P.dismissed) < 0 && active() == P.hidden,
                               {{"tab", tab(P.dismissed)}, {"active", active()}})) return;
        if (!presentationCheck("dismissed_manual_open_started",
                               ui::featureTreeOpenPath(st, P.dismissedPath), {{"path", P.dismissedPath}})) return;
        ++P.step; return;
    case 10:
        if (active() != P.dismissed || tab(P.dismissed) < 0 || st.rpc.busy()) return;
        if (!presentationCheck("dismissed_manual_open_restores_live_view",
                               tabCount(P.dismissed) == 1 && st.docTabs[tab(P.dismissed)].path == P.dismissedPath,
                               {{"count", tabCount(P.dismissed)}, {"active", active()}})) return;
        P.report["ok"] = true;
        P.done = true;
        P.capture = P.dir + "/final.png";
        return;
    }
#endif
}

bool presentationEndFrame(AppState& st, int dw, int dh, const char* screenshotPath, bool& breakLoop) {
    auto& P = g_presentation;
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
        std::ofstream out(P.dir + "/report.json", std::ios::trunc);
        out << P.report.dump(2) << '\n';
        out.close();
        if (P.failed || !out) {
            core::framestats::flushReport();
            std::fflush(nullptr);
            std::_Exit(EXIT_FAILURE);
        }
    }
    return true;
}

}  // namespace scenario_detail
