// Chudware worker job launcher (extracted from gui_app.cpp).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <cmath>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "jobs.h"
#include "fs_backend.h"
#include <map>

#include "app_state.h"


#include "../worker_client.h"

// Crash guard for the detached agent-job threads below: an exception escaping a
// detached std::thread calls std::terminate -> SIGABRT and kills the whole app
// (the classic case is an nlohmann type_error on a malformed run result, e.g.
// result.value("error", ...) when the field is null/an object). Land the job in
// a normal error state instead so the chat drain paints a failure card.
static void failJobFromEscapedException(const std::shared_ptr<JobState>& job, const std::string& what) {
    std::lock_guard<std::mutex> lk(job->mtx);
    job->error = "agent job error: " + what;
    job->errorDetail = job->error;
    job->errorIsCad = false;
    job->converged = false;
    if (job->stopReason.empty()) job->stopReason = "runtime_error";
    job->ready = true;
    job->running = false;
}

namespace {
std::mutex cellHandlesMutex;
struct CellSessionBinding { std::string handle, provider; };
std::map<std::string, CellSessionBinding> cellSessions;

std::string jsonString(const nlohmann::json& value, const char* key) {
    if (!value.is_object() || !value.contains(key) || !value[key].is_string()) return {};
    return value[key].get<std::string>();
}
bool opaqueHandle(const nlohmann::json& value) {
    return value.is_string() && !value.get_ref<const std::string&>().empty() &&
           value.get_ref<const std::string&>().size() <= 1024 &&
           value.get_ref<const std::string&>().find('\0') == std::string::npos;
}

bool mintCellAgentHandles(WorkerClient& worker, const std::shared_ptr<JobState>& job,
                          AgentJobRpcRoute& route, std::string& err) {
    if (!route.cell) return true;
    const CellHandleCall call = [&worker](const nlohmann::json& request, nlohmann::json& reply,
                                          std::string& callErr) {
        return worker.call("agent_handles_new", request, reply, callErr, 30000);
    };
    if (!issueCellAgentHandles(call, route, job->convId, err)) return false;
    const auto pendingCancel = publishCellAgentRunHandle(
        *job, route.params["run_id"].get<std::string>());
    if (!pendingCancel.empty()) {
        nlohmann::json cancelled;
        if (!worker.callAgentCancel(pendingCancel, cancelled, err, jsonString(route.params, "provider"))) {
            if (err.empty()) err = "Cell refused pending run cancellation";
            return false;
        }
        std::lock_guard<std::mutex> lock(job->mtx);
        job->stopReason = "cancelled";
        job->converged = false;
        job->ready = true;
        job->running = false;
        err.clear();
        return false;
    }
    return true;
}


std::string nextAgentRunId() {
    static std::atomic<unsigned long long> sequence{0};
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    return "gui-" + std::to_string(micros) + "-" +
           std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}


// The online turn budget is the caller's: an explicit positive `timeout` (seconds) rides to
// agent_admin_turn and bounds omp_host's wait (abort + stop_reason "turn_budget" when it
// expires); the client wait is that budget plus slack so the worker's structured reply arrives
// first. An ordinary GUI turn sends NO budget and has no wall-clock stop: the old fixed
// 900 000 ms client deadline (2026-09-24), then the 7200 s default, both ended healthy turns
// mid-build. Stop, worker/daemon loss and app teardown still end an unbudgeted wait.
constexpr int kOnlineTurnSlackS = 120;
// WorkerClient/engine_backend: a negative timeout waits for the response itself.
constexpr int kWaitForResponseMs = -1;

bool positiveTurnBudget(const nlohmann::json& value) {
    if (!value.is_number()) return false;
    const double seconds = value.get<double>();
    return std::isfinite(seconds) && seconds > 0;
}

// No reply envelope at all: the connection to hostd was lost, not the turn. hostd keeps
// running it, so the job re-attaches instead of reporting a failure. The turn's own budget
// running out on the client ("engine call timed out") is not a loss: that turn is stopped.
bool turnTransportLost(bool ok, const nlohmann::json& result, const std::string& err) {
    return !ok && (!result.is_object() || result.empty()) &&
           err.rfind("engine call timed out", 0) != 0;
}

void pushTurnStatus(JobState& job, const char* phase, const char* text, bool lasting = false) {
    AgentEvent event;
    event.kind = "orch_status";
    event.notes = text;
    std::string runId;
    {
        std::lock_guard<std::mutex> lock(job.mtx);
        runId = job.runId;
    }
    event.data = std::make_shared<const nlohmann::json>(
        nlohmann::json{{"kind", "status"}, {"phase", phase}, {"text", text}, {"run_id", runId},
                       {"lasting", lasting}});
    std::lock_guard<std::mutex> lock(job.evMtx);
    job.events.push_back(std::move(event));
}

// How long a job keeps trying to re-attach before it gives up on the turn (and stops it).
// hostd stops a turn nobody is attached to after its own, longer grace.
constexpr int kReattachBudgetMs = 90000;

// Re-attach to this job's turn after its connection dropped: replay the events after the last
// one shown, stream the rest and take the turn's own reply. False when the engine stays
// unreachable for the budget or no longer knows the run (`unknown`).
bool reattachAgentTurn(WorkerClient& w, const std::shared_ptr<JobState>& job,
                       const WorkerClient::EventFn& onEvent, nlohmann::json& result,
                       std::string& err, bool& unknown) {
    std::string runId;
    {
        std::lock_guard<std::mutex> lock(job->mtx);
        runId = job->runId;
    }
    if (runId.empty()) return false;
    pushTurnStatus(*job, "reconnecting", "Reconnecting to the engine\xe2\x80\xa6");
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kReattachBudgetMs);
    int backoffMs = 250;
    for (;;) {
        if (job->stopRequested.load()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
        backoffMs = std::min(backoffMs * 2, 5000);
        std::uint64_t after = 0;
        {
            std::lock_guard<std::mutex> lock(job->mtx);
            after = job->lastTurnSeq;
        }
        nlohmann::json reply;
        std::string attachErr;
        const bool ok = w.call("agent_turn_attach", {{"run_id", runId}, {"after_seq", after}},
                               reply, attachErr, kWaitForResponseMs, onEvent);
        if (!turnTransportLost(ok, reply, attachErr)) {
            const std::string code = jsonString(reply, "code");
            const std::string message = jsonString(reply, "message");
            // The engine restarted, the run ended long ago, or this hostd predates re-attach.
            if (code == "unknown_run" || code == "not_found" ||
                message.find("unknown method") != std::string::npos ||
                attachErr.find("unknown method") != std::string::npos) {
                err = message.empty() ? attachErr : message;
                unknown = code == "unknown_run";
                return false;
            }
            pushTurnStatus(*job, "reconnected", "Reconnected to the engine");
            result = std::move(reply);
            err = std::move(attachErr);
            return ok || result.is_object();
        }
        err = attachErr;
        if (job->stopRequested.load() || std::chrono::steady_clock::now() >= deadline) return false;
    }
}

// A client-side wait expiring is not a provider failure: name it for what it is.
std::string transportStopReason(const std::string& err) {
    return err.rfind("engine call timed out", 0) == 0 ? "client_timeout" : "runtime_error";
}

// A call that stops the engine every time must not keep restarting it.
constexpr int kMaxEngineRestarts = 2;

// Run the turn to its reply, through lost connections and engine restarts.
bool callAgentTurn(WorkerClient& w, const std::shared_ptr<JobState>& job, AgentJobRpcRoute& route,
                   const WorkerClient::EventFn& onEvent, nlohmann::json& result,
                   std::string& err) {
    for (int restarts = 0;; ++restarts) {
        const bool ok =
            w.call(route.method, route.params, result, err, agentJobWaitMs(route), onEvent);
        if (!turnTransportLost(ok, result, err)) return ok;
        nlohmann::json attached;
        std::string attachErr;
        bool unknown = false;
        if (reattachAgentTurn(w, job, onEvent, attached, attachErr, unknown)) {
            result = std::move(attached);
            err = std::move(attachErr);
            return true;
        }
        if (!unknown || restarts == kMaxEngineRestarts || !continueTurnAfterRestart(*job, route)) {
            if (!attachErr.empty()) err += " (reconnect failed: " + attachErr + ")";
            if (unknown) {
                std::lock_guard<std::mutex> lock(job->mtx);
                job->errorHuman = "The CAD engine restarted while the agent was working. Unsaved "
                                  "parts come back from autosave. Send \"continue\" to go on.";
            }
            return false;
        }
        pushTurnStatus(*job, "notice",
                       "The CAD engine restarted. Continuing from where the agent stopped.", true);
        result = nlohmann::json();
        err.clear();
    }
}

}  // namespace

bool continueTurnAfterRestart(JobState& job, AgentJobRpcRoute& route) {
    std::lock_guard<std::mutex> lock(job.mtx);
    if (route.cell || job.isCompaction || job.stopRequested.load()) return false;
    job.runId = nextAgentRunId();
    job.lastTurnSeq = 0;
    job.stopReason.clear();
    job.errorDetail.clear();
    job.errorHuman.clear();
    auto& options = route.params["options"];
    route.params["run_id"] = job.runId;
    if (options.contains("run_id")) options["run_id"] = job.runId;
    // Cut off before the conversation was on disk: nothing has seen the request yet, so send it.
    if (job.sessionFile.empty()) return true;
    route.params["omp_session_file"] = options["omp_session_file"] = job.sessionFile;
    for (const char* sent : {"attachments", "context_refs"}) {
        route.params.erase(sent);
        options.erase(sent);
    }
    route.params["request"] =
        "The CAD engine restarted and cut off your last turn. A CAD call that was running then did "
        "not finish, and the same call can stop the engine again, so do that step another way. "
        "Unsaved edits return from autosave: call recover_parts(), then list_parts(). Check what "
        "is there, then go on with the task from where it stopped.";
    return true;
}

std::string cellAgentSessionHandle(const std::string& convId) {
    std::lock_guard<std::mutex> lock(cellHandlesMutex);
    const auto it = cellSessions.find(convId);
    return it == cellSessions.end() ? std::string() : it->second.handle;
}

std::string cellAgentSessionProvider(const std::string& convId) {
    std::lock_guard<std::mutex> lock(cellHandlesMutex);
    const auto it = cellSessions.find(convId);
    return it == cellSessions.end() ? std::string() : it->second.provider;
}

void bindCellAgentSessionHandle(const std::string& convId, const std::string& handle,
                                const std::string& provider) {
    std::lock_guard<std::mutex> lock(cellHandlesMutex);
    if (handle.empty()) cellSessions.erase(convId);
    else if (handle.size() <= 1024 && handle.find('\0') == std::string::npos) {
        auto& binding = cellSessions[convId];
        binding.handle = handle;
        if (!provider.empty()) binding.provider = provider;
    }
}

void clearCellAgentSessionHandles() {
    std::lock_guard<std::mutex> lock(cellHandlesMutex);
    cellSessions.clear();
}

bool applyCellAgentHandles(AgentJobRpcRoute& route, const nlohmann::json& reply,
                           std::string& err) {
    err.clear();
    if (!reply.is_object() || !reply.contains("ok") || reply["ok"] != true ||
        !reply.contains("run_id") || !opaqueHandle(reply["run_id"]) ||
        !reply.contains("session_id") || !opaqueHandle(reply["session_id"])) {
        // Surface the cell's own refusal (reason, else code) rather than hiding it.
        std::string reason = jsonString(reply, "reason");
        if (reason.empty()) reason = jsonString(reply, "code");
        err = reason.empty() ? "Cell did not issue agent handles"
                             : "Cell did not issue agent handles: " + reason;
        return false;
    }
    route.params["run_id"] = reply["run_id"];
    route.params["session_id"] = reply["session_id"];
    route.params["options"]["session_id"] = reply["session_id"];
    return true;
}

bool issueCellAgentHandles(const CellHandleCall& call, AgentJobRpcRoute& route,
                           const std::string& convId, std::string& err) {
    nlohmann::json request = nlohmann::json::object(), reply;
    const auto session = route.params.find("session_id");
    if (session != route.params.end()) request["session_id"] = *session;
    if (!call(request, reply, err)) return false;
    if (request.contains("session_id") && jsonString(reply, "code") == "not_found") {
        // The chat outlived the cell's session state (e.g. an idle-stopped demo container
        // resumed on the same /work and /data): continue in a fresh session instead of
        // refusing every later turn, and hand it the visible conversation. The binding
        // (and its provider) is replaced only once the new session is issued.
        route.params.erase("session_id");
        route.params["options"].erase("session_id");
        reply = nlohmann::json();
        if (!call(nlohmann::json::object(), reply, err)) return false;
        if (!route.resumeSeed.empty() && route.params.contains("request") &&
            route.params["request"].is_string())
            route.params["request"] =
                route.params["request"].get<std::string>() + "\n\n" + route.resumeSeed;
    }
    if (!applyCellAgentHandles(route, reply, err)) return false;
    bindCellAgentSessionHandle(convId, route.params["session_id"].get<std::string>(),
                               jsonString(route.params, "provider"));
    return true;
}

namespace {
constexpr size_t kResumeSeedMaxChars = 12000;
constexpr size_t kResumeSeedMessageMaxChars = 2000;
}  // namespace

std::string cellResumeSeed(const std::vector<ChatMsg>& chat) {
    std::vector<const ChatMsg*> turns;
    for (const ChatMsg& m : chat)
        if (!m.running && !m.compactionRun && m.errKind == ERR_NONE && !m.text.empty())
            turns.push_back(&m);
    if (!turns.empty() && turns.back()->fromUser) turns.pop_back();
    std::vector<std::string> lines;
    size_t total = 0;
    for (auto it = turns.rbegin(); it != turns.rend(); ++it) {
        std::string text = (*it)->text;
        if (text.size() > kResumeSeedMessageMaxChars)
            text = text.substr(0, kResumeSeedMessageMaxChars) + " [...]";
        std::string line = ((*it)->fromUser ? "User: " : "Assistant: ") + text;
        if (total + line.size() > kResumeSeedMaxChars) break;
        total += line.size();
        lines.push_back(std::move(line));
    }
    if (lines.empty()) return {};
    std::string seed =
        "RESUMED CONVERSATION\n"
        "- The previous agent session for this chat is no longer available, so this turn "
        "starts a new one. The visible conversation so far, oldest first, is below for "
        "context; ids it quotes may be stale.";
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) seed += "\n\n" + *it;
    return seed;
}
std::string requestCellAgentStop(JobState& job) {
    std::lock_guard<std::mutex> lock(job.mtx);
    if (job.stopRequested.exchange(true)) return {};
    return job.runId;
}

std::string publishCellAgentRunHandle(JobState& job, const std::string& handle) {
    std::lock_guard<std::mutex> lock(job.mtx);
    job.runId = handle;
    return job.stopRequested.load() ? handle : std::string();
}

int agentJobWaitMs(const AgentJobRpcRoute& route) {
    const auto it = route.params.find("timeout");
    if (it == route.params.end() || !positiveTurnBudget(*it)) return kWaitForResponseMs;
    const double ms = (it->get<double>() + kOnlineTurnSlackS) * 1000.0;
    return ms >= 2147483647.0 ? 2147483647 : (int)ms;
}

AgentJobRpcRoute buildAgentJobRpcRoute(const std::string& request, const std::string& docId,
                                      const std::string& convId, bool cam,
                                      const nlohmann::json& extra, bool mission,
                                      bool cell) {
    nlohmann::json options = nlohmann::json::object();
    options["advisor"] = true;
    if (!mission) options["cam"] = cam;
    if (extra.is_object() && extra.contains("options") && extra["options"].is_object()) {
        for (auto it = extra["options"].begin(); it != extra["options"].end(); ++it)
            options[it.key()] = it.value();
    }

    AgentJobRpcRoute route;
    route.cell = cell;
    route.method = "agent_admin_turn";
    route.params = {{"request", request}, {"doc_id", docId}, {"options", options}};
    if (extra.is_object()) {
        for (auto it = extra.begin(); it != extra.end(); ++it) {
            if (it.key() != "options" && it.key() != "resume_seed" &&
                !route.params.contains(it.key()))
                route.params[it.key()] = it.value();
        }
        if (cell) route.resumeSeed = jsonString(extra, "resume_seed");
    }

    // agent_admin_turn consumes these values at the top level. Keep the options object too:
    // host-tool context still uses its full shape.
    for (auto it = options.begin(); it != options.end(); ++it)
        if (!route.params.contains(it.key())) route.params[it.key()] = it.value();
    // The composer's user-picked mode (options.mode: "agent"|"plan"|"ask") is authoritative —
    // never re-derived from the request text. A mission run still forces the swarm lane.
    const std::string optionMode = jsonString(options, "mode");
    route.params["mode"] = mission ? std::string("swarm")
                                   : (optionMode.empty() ? std::string("agent") : optionMode);
    route.params["options"]["mode"] = route.params["mode"];

    if (cell) {
        // Discard local conversation/run IDs and IDBFS/runtime paths. A resumed
        // session can only come from the binding created by a cell reply.
        for (const char* key : {"run_id", "session_id", "sessions_dir", "omp_session_file",
                                "omp_session_dir", "omp_session_id"}) {
            route.params.erase(key);
            route.params["options"].erase(key);
        }
        const std::string session = cellAgentSessionHandle(convId);
        if (!session.empty()) route.params["session_id"] = session;
        for (auto* object : {&route.params, &route.params["options"]}) {
            auto workspace = object->find("workspace_dir");
            if (workspace != object->end()) {
                std::string relative;
                if (!workspace->is_string() ||
                    !chudware::workspaceRelativePath(workspace->get<std::string>(),
                                                     relative, route.error)) {
                    if (route.error.empty()) route.error = "Invalid workspace-relative path";
                    return route;
                }
                *workspace = relative.empty() ? "." : relative;
            }
        }
        for (auto* object : {&route.params, &route.params["options"]}) {
            auto attachments = object->find("attachments");
            if (attachments == object->end() || !attachments->is_array()) continue;
            for (auto& attachment : *attachments) {
                if (!attachment.is_object()) {
                    route.error = "Invalid attachment";
                    return route;
                }
                auto path = attachment.find("path");
                if (path == attachment.end()) continue;
                std::string relative;
                if (!path->is_string() ||
                    !chudware::workspaceRelativePath(path->get<std::string>(),
                                                     relative, route.error)) {
                    if (route.error.empty()) route.error = "Invalid workspace-relative path";
                    return route;
                }
                *path = relative;
            }
        }
    } else {
        std::string runId = jsonString(route.params, "run_id");
        if (runId.empty()) runId = nextAgentRunId();
        route.params["run_id"] = runId;
        std::string sessionId = jsonString(route.params, "session_id");
        if (sessionId.empty()) sessionId = convId;
        if (sessionId.empty()) sessionId = runId;
        route.params["session_id"] = sessionId;
    }
    // No default budget: an absent/zero/invalid `timeout` means the turn has no wall-clock
    // stop, so never forward a non-budget value the worker would have to second-guess.
    const auto timeout = route.params.find("timeout");
    if (timeout != route.params.end() && !positiveTurnBudget(*timeout))
        route.params.erase(timeout);
    return route;
}

nlohmann::json normalizeAgentAdminTurnResult(const nlohmann::json& result, bool mission) {
    if (!result.is_object()) return result;
    nlohmann::json mapped = result;
    const bool accepted = result.contains("ok") && result["ok"].is_boolean() &&
                          result["ok"].get<bool>();
    if (!accepted) {
        const std::string reason = result.value("reason", std::string());
        if (!reason.empty()) {
            mapped["error"] = reason;
            mapped["error_detail"] = reason;
        }
        if (!mapped.contains("stop_reason")) {
            const auto turn = result.find("turn");
            mapped["stop_reason"] = turn != result.end() && turn->is_object()
                ? turn->value("stop_reason", std::string("runtime_error"))
                : "runtime_error";
        }
        return mapped;
    }
    if (!result.contains("turn") || !result["turn"].is_object()) return mapped;

    const nlohmann::json& turn = result["turn"];
    const bool cancelled = turn.value("cancelled", false) ||
                           turn.value("stop_reason", std::string()) == "cancelled";
    const bool success = turn.value("success", !cancelled);
    mapped["status"] = cancelled ? "cancelled" : (success ? "done" : "failed");
    mapped["stop_reason"] =
        turn.value("stop_reason", std::string(success ? "completed" : "runtime_error"));
    const std::string runId = turn.value("run_id", std::string());
    if (!runId.empty()) mapped["run_id"] = runId;
    const std::string text = turn.value("result", std::string());
    if (mission) {
        mapped["verdict"] = text;
    } else {
        mapped["lane"] = "general";
        mapped["summary"] = text;
    }
    return mapped;
}

void consumeAgentJobEvent(const std::shared_ptr<JobState>& job, const nlohmann::json& data,
                          bool mission, bool actorBroadcast) {
    std::string runId = jstr(data, "run_id");
    {
        std::lock_guard<std::mutex> lock(job->mtx);
        // The cell broadcasts all of this actor's events to every connection,
        // including each concurrent turn's callback. Its handle was published
        // before dispatch; never guess, bind, or accept another run's event.
        if (actorBroadcast && (runId.empty() || runId != job->runId)) return;
        if (job->runId.empty() && !runId.empty()) job->runId = std::move(runId);
        // hostd numbers a turn's events. After a re-attach the replay can overlap what this
        // job already showed, and a cell broadcast can repeat a turn socket's copy.
        const auto seq = data.find("turn_seq");
        if (seq != data.end() && seq->is_number_unsigned()) {
            const auto n = seq->get<std::uint64_t>();
            if (n <= job->lastTurnSeq) return;
            job->lastTurnSeq = n;
        }
        if (jstr(data, "kind") == "agent.session") job->sessionFile = jstr(data, "omp_session_file");
    }
    AgentEvent event;
    const std::string kind = jstr(data, "kind");
    event.kind = "orch_" + kind;
    event.data = std::make_shared<const nlohmann::json>(data);

    const std::string stage = jstr(data, "stage");
    const std::string role = jstr(data, "role");
    if (kind == "stage_started") {
        event.notes = stage + " > " + role + " attempt " +
                      std::to_string(jint(data, "attempt") + 1) + "...";
    } else if (mission && kind == "mission_task_started") {
        event.notes = jstr(data, "title");
    } else if (kind == "run_finished" || (mission && kind == "mission_finished")) {
        event.notes = "run " + jstr(data, "status");
        std::string stopReason = jstr(data, "stop_reason");
        std::string detail = jstr(data, "error_detail");
        if (detail.empty()) detail = jstr(data, "error");
        const std::string human = jstr(data, "error_human");
        if (detail.empty()) detail = human;
        if (!stopReason.empty() || !detail.empty() || !human.empty()) {
            std::lock_guard<std::mutex> lock(job->mtx);
            if (!stopReason.empty() && job->stopReason.empty())
                job->stopReason = std::move(stopReason);
            if (!detail.empty() && job->errorDetail.empty()) job->errorDetail = std::move(detail);
            if (!human.empty() && job->errorHuman.empty()) job->errorHuman = human;
        }
    } else if (!mission && kind == "provider_call") {
        const std::string provider = jstr(data, "provider");
        const std::string model = jstr(data, "model");
        const int http = jint(data, "http_status");
        const int latency = jint(data, "latency_ms");
        char buffer[160];
        if (http > 0)
            std::snprintf(buffer, sizeof(buffer), "%s · %s HTTP %d %dms", provider.c_str(),
                          model.c_str(), http, latency);
        else
            std::snprintf(buffer, sizeof(buffer), "%s · %s transport %dms", provider.c_str(),
                          model.c_str(), latency);
        event.notes = buffer;
    } else if (mission && kind == "swarm_wave") {
        const int wave = jint(data, "wave");
        const int total = jint(data, "total_waves");
        char buffer[64];
        if (total > 0)
            std::snprintf(buffer, sizeof(buffer), "Wave %d/%d", wave, total);
        else
            std::snprintf(buffer, sizeof(buffer), "Wave %d", wave);
        event.notes = buffer;
    } else if (mission && kind == "firm_bids") {
        event.notes = "Collecting firm bids...";
    } else if (mission && kind == "firm_award") {
        const std::string firm = jstr(data, "firm");
        event.notes = firm.empty() ? "Firm awarded" : ("Awarded " + firm);
    } else if (mission && kind == "firm_team") {
        event.notes = "Assembling firm team...";
    } else if (mission && kind == "advisor") {
        event.notes = stage.empty() ? "Advisor" : ("Advisor \xc2\xb7 " + stage);
    } else if (mission && kind == "sub_run") {
        const std::string purpose = jstr(data, "purpose");
        const std::string status = jstr(data, "status");
        if (!purpose.empty() && !status.empty())
            event.notes = purpose + " (" + status + ")";
        else if (!purpose.empty())
            event.notes = purpose;
        else
            event.notes = "Sub-run";
    }

    std::lock_guard<std::mutex> lock(job->evMtx);
    job->events.push_back(std::move(event));
}

bool agentEventsPending(JobState& job) {
    std::lock_guard<std::mutex> lock(job.evMtx);
    return !job.events.empty();
}

bool takeAgentEvent(JobState& job, AgentEvent& event) {
    std::lock_guard<std::mutex> lock(job.evMtx);
    if (job.events.empty()) return false;
    event = std::move(job.events.front());
    job.events.pop_front();
    if (event.kind != "orch_assistant_delta" || !event.data || !event.data->is_object())
        return true;
    const auto text = event.data->find("text");
    if (text == event.data->end() || !text->is_string() || text->get_ref<const std::string&>().empty())
        return true;  // empty flushes retain their own stream-boundary semantics
    std::shared_ptr<nlohmann::json> merged;
    for (size_t n = 1; n < 128 && !job.events.empty(); ++n) {
        const AgentEvent& next = job.events.front();
        if (next.kind != event.kind || !next.data || !next.data->is_object()) break;
        const auto& a = *event.data;
        const auto& b = *next.data;
        const auto bt = b.find("text");
        if (bt == b.end() || !bt->is_string() || bt->get_ref<const std::string&>().empty()) break;
        bool same = true;
        const auto equivalent = [&](const nlohmann::json& left, const nlohmann::json& right) {
            for (auto it = left.begin(); it != left.end(); ++it) {
                if (it.key() == "text" || it.key() == "ts" || it.key() == "timestamp") continue;
                const auto other = right.find(it.key());
                if (other == right.end() || *other != *it) return false;
            }
            return true;
        };
        same = equivalent(a, b) && equivalent(b, a);
        if (!same) break;  // includes channel, run, agent, span and unknown metadata
        const size_t bytes = merged ? (*merged)["text"].get_ref<const std::string&>().size()
                                    : text->get_ref<const std::string&>().size();
        if (bytes + bt->get_ref<const std::string&>().size() > 65536) break;
        if (!merged) merged = std::make_shared<nlohmann::json>(a);
        (*merged)["text"].get_ref<std::string&>() += bt->get_ref<const std::string&>();
        for (const char* key : {"ts", "timestamp"})
            if (b.contains(key)) (*merged)[key] = b[key];
        job.events.pop_front();
    }
    if (merged) event.data = std::move(merged);
    return true;
}

// Agent launcher. `buildAgentJobRpcRoute` selects the long-lived worker entry (`agent_admin_turn`);
// the streamed-event and JobState drain are shared with missions.
void launchAgentRunV2(WorkerClient& w, std::shared_ptr<JobState> job,
                      const std::string& convId, const std::string& docKey,
                      const std::string& request, const std::string& docId, bool cam,
                      const nlohmann::json& extra) {
    if (job->running.exchange(true)) return;
    job->ready = false;
    job->kind = JOB_DESIGN;
    {
        std::lock_guard<std::mutex> lk(job->mtx);
        job->error.clear(); job->stl.clear(); job->info.clear();
        job->errorIsCad = false;
        job->converged = true; job->stopReason.clear(); job->errorDetail.clear();
        job->errorHuman.clear();
        job->isMission = false; job->missionVerdict.clear();
        job->isCompaction = extra.is_object() && extra.contains("compact") &&
                            extra["compact"].is_object();
        job->compactionTurn = nullptr;
        job->compactionCommand = job->isCompaction ? request : std::string();
        job->generalLane = false; job->agentSummary.clear();
        job->missionPartial = false;
        job->missionTasksCompleted = 0;
        job->missionTasksFailed = 0;
        job->missionTasksTotal = 0;
        job->planReady = false; job->planReadyJson.clear();
        job->partName.clear();
        job->finalRevision = 0;
        job->runId.clear();
        job->lastTurnSeq = 0;
        job->sessionFile.clear();
        job->convId = convId;
        job->docKey = docKey;
        job->runDocId = docId;
    }
    { std::lock_guard<std::mutex> lk(job->evMtx); job->events.clear(); }
    AgentJobRpcRoute route =
        buildAgentJobRpcRoute(request, docId, convId, cam, extra, /*mission=*/false);
    if (!route.error.empty()) {
        failJobFromEscapedException(job, route.error);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(job->mtx);
        job->runId = route.params.value("run_id", std::string());
#ifdef __EMSCRIPTEN__
        job->provider = jsonString(route.params, "provider");
#endif
    }

    // Capture the shared_ptr BY VALUE (not &job) so the JobState outlives this run even if
    // AppState::runs rehashes the map from another launch on the GL thread meanwhile.
    std::thread([&w, job, route = std::move(route)]() mutable {
        nlohmann::json result;
        std::string err;
        try {
        if (!mintCellAgentHandles(w, job, route, err)) {
            if (!err.empty()) failJobFromEscapedException(job, err);
            return;
        }

        WorkerClient::EventFn onEvent = [&job, cell = route.cell](const nlohmann::json& data) {
            consumeAgentJobEvent(job, data, /*mission=*/false, cell);
        };
        const bool ok = callAgentTurn(w, job, route, onEvent, result, err);
        if (ok) result = normalizeAgentAdminTurnResult(result, /*mission=*/false);
        // Transport loss (timeout/closed) orphans the daemon-side run: hostd keeps
        // executing — and billing — with no client attached. A user resubmit then
        // burns quota twice. Best-effort auto-cancel the orphan BEFORE taking job->mtx:
        // the side-socket connect can block seconds against a sick daemon, and the GL
        // thread takes job->mtx every frame.
        bool orphanCancelled = false;
        if (!ok) {
            std::string orphanId;
            { std::lock_guard<std::mutex> lk(job->mtx); orphanId = job->runId; }
            if (!orphanId.empty()) {
                nlohmann::json cr;
                std::string ce;
                if (w.callAgentCancel(orphanId, cr, ce, route.cell ? jsonString(route.params, "provider") : "") &&
                    cr.value("cancelled", false))
                    orphanCancelled = true;
            }
        }
        std::lock_guard<std::mutex> lk(job->mtx);
        if (!ok) {
            // Hard transport/DLL failure — no result payload.
            job->error = err;
            job->errorIsCad = false;
            job->converged = false;
            if (job->stopReason.empty()) job->stopReason = transportStopReason(err);
            if (job->errorDetail.empty()) job->errorDetail = err;
            if (orphanCancelled)
                job->errorDetail += " (orphaned run auto-cancelled after transport loss)";
        } else if (job->isCompaction) {
            // Maintenance has no answer prose, plan gate, or geometry result to interpret.
            if (result.contains("turn") && result["turn"].is_object())
                job->compactionTurn = std::move(result["turn"]);
            job->converged = jstr(result, "status") == "done";
            job->stopReason = jstr(result, "stop_reason");
            if (!job->converged && job->stopReason != "cancelled" &&
                job->stopReason != "skipped") {
                job->errorDetail = jstr(result, "error_detail");
                if (job->errorDetail.empty()) job->errorDetail = jstr(result, "error");
                if (job->errorDetail.empty()) job->errorDetail = jstr(result, "reason");
                if (job->errorDetail.empty())
                    job->errorDetail = job->stopReason.empty()
                                           ? "Compaction failed" : job->stopReason;
                job->error = job->errorDetail;
            }
        } else {
            // Online agent_admin_turn results are normalized above to the legacy JobState shape;
            // both may return {ok:false,error}.
            if (result.contains("revision") && result["revision"].is_number_integer())
                job->finalRevision = result["revision"].get<int>();
            const bool preRunFail = result.contains("ok") && result["ok"].is_boolean() &&
                                    !result["ok"].get<bool>();
            if (preRunFail) {
                std::string detail = job->errorDetail;
                if (detail.empty()) detail = result.value("error_detail", std::string());
                if (detail.empty()) detail = result.value("error", std::string());
                if (detail.empty()) detail = err.empty() ? (route.method + " failed") : err;
                // The worker names a front-door refusal's code (demo_quota_exhausted, …) beside
                // its sentence; keep it in OMP's "(type=<code>)" form so the chat recognises it.
                const std::string errorType = result.value("error_type", std::string());
                if (!errorType.empty() && detail.find(errorType) == std::string::npos)
                    detail += " (type=" + errorType + ")";
                job->error = detail;
                job->errorDetail = detail;
                job->errorIsCad = false;
                job->converged = false;
                job->stopReason = result.value("stop_reason", std::string("provider_error"));
            } else {
                // Always remember run_id from the result (backup if events lagged).
                {
                    std::string rid = result.value("run_id", std::string());
                    if (!rid.empty() && job->runId.empty()) job->runId = std::move(rid);
                }
                const std::string status = result.value("status", std::string());
                std::string sr = result.value("stop_reason", std::string());
                // User cancelled — soft success for drain discard path (stopRequested).
                if (status == "cancelled" || sr == "cancelled") {
                    job->converged = false;
                    job->stopReason = "cancelled";
                    // Leave error empty so the drain doesn't paint a failure card if
                    // stopRequested was cleared race-y; requestStopRun already finalized UI.
                } else {
                // User-facing gate ONLY for manual Plan / advisor escalate — not agent-decided
                // plans (those execute after in-core advisor approval and return status done).
                const bool isPlanReady =
                    (status == "plan_ready") ||
                    (sr == "awaiting_plan_approval") ||
                    (sr == "needs_user_decision") ||
                    (sr == "plan_only");
                if (isPlanReady) {
                    job->planReady = true;
                    job->converged = true;
                    if (sr.empty()) sr = "awaiting_plan_approval";
                    job->stopReason = sr;
                    nlohmann::json stash = nlohmann::json::object();
                    if (result.contains("plan")) stash["plan"] = result["plan"];
                    if (result.contains("tasks")) stash["tasks"] = result["tasks"];
                    if (result.contains("summary") && result["summary"].is_string())
                        stash["summary"] = result["summary"];
                    if (result.contains("execution_style") && result["execution_style"].is_string())
                        stash["execution_style"] = result["execution_style"];
                    else if (result.contains("structure") && result["structure"].is_string())
                        stash["execution_style"] = result["structure"];
                    std::string reason = result.value("reason", std::string());
                    if (reason.empty()) reason = result.value("verdict", std::string());
                    if (reason.empty()) reason = result.value("advisor_reason", std::string());
                    if (!reason.empty()) stash["reason"] = reason;
                    if (!stash.empty()) job->planReadyJson = stash.dump();
                } else {
                    job->converged = (status == "done");
                    if (!sr.empty()) job->stopReason = sr;
                    // General lane (no geometry pipeline): keep the turn's own
                    // handoff prose — the drain must not substitute a built-
                    // geometry claim for a run that touched no geometry.
                    if (result.value("lane", std::string()) == "general") {
                        job->generalLane = true;
                        job->agentSummary = result.value("summary", std::string());
                    }
                    std::string ed = result.value("error_detail", std::string());
                    if (ed.empty()) ed = result.value("error", std::string());
                    // error_human is the actionable one-liner, NOT a stand-in for the raw
                    // detail — keep both (headline + supporting body on the chat card).
                    const std::string eh = result.value("error_human", std::string());
                    if (ed.empty()) ed = eh;
                    if (!ed.empty()) job->errorDetail = ed;
                    if (!eh.empty()) job->errorHuman = eh;
                    // Failed run with detail but no hard error string — still surface it so
                    // the chat card prefers errorDetail over the generic early-stop prose.
                    if (!job->converged && job->error.empty() && !job->errorDetail.empty()) {
                        job->error = job->errorDetail;
                        job->errorIsCad = (job->stopReason == "failed" ||
                                          job->stopReason == "no_code" ||
                                          job->stopReason == "max_iters" ||
                                          job->stopReason == "model_failed" ||
                                          job->stopReason == "decompose_failed");
                    }
                    // Part-naming stage: AI-chosen display name for the built part.
                    {
                        std::string pn = result.value("part_name", std::string());
                        if (!pn.empty()) job->partName = std::move(pn);
                    }
                }
                }  // end !cancelled
            }
        }
        job->ready = true;
        job->running = false;
        } catch (const std::exception& e) {
            failJobFromEscapedException(job, e.what());
        } catch (...) {
            failJobFromEscapedException(job, "unknown exception");
        }
    }).detach();
}

// Mission launcher: same `agent_admin_turn` entry and event drain as a normal run, with
// swarm routing.
void launchMissionRun(WorkerClient& w, std::shared_ptr<JobState> job,
                      const std::string& convId, const std::string& docKey,
                      const std::string& request, const std::string& docId,
                      const nlohmann::json& extra) {
    if (job->running.exchange(true)) return;
    job->ready = false;
    job->kind = JOB_DESIGN;
    {
        std::lock_guard<std::mutex> lk(job->mtx);
        job->error.clear(); job->stl.clear(); job->info.clear();
        job->errorIsCad = false;
        job->converged = true; job->stopReason.clear(); job->errorDetail.clear();
        job->errorHuman.clear();
        job->isMission = true; job->missionVerdict.clear();
        job->isCompaction = false; job->compactionTurn = nullptr;
        job->generalLane = false; job->agentSummary.clear();
        job->missionPartial = false;
        job->missionTasksCompleted = 0;
        job->missionTasksFailed = 0;
        job->missionTasksTotal = 0;
        job->planReady = false; job->planReadyJson.clear();
        job->partName.clear();
        job->finalRevision = 0;
        job->runId.clear();
        job->lastTurnSeq = 0;
        job->sessionFile.clear();
        job->convId = convId;
        job->docKey = docKey;
        job->runDocId = docId;
    }
    { std::lock_guard<std::mutex> lk(job->evMtx); job->events.clear(); }
    AgentJobRpcRoute route =
        buildAgentJobRpcRoute(request, docId, convId, /*cam=*/false, extra, /*mission=*/true);
    if (!route.error.empty()) {
        failJobFromEscapedException(job, route.error);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(job->mtx);
        job->runId = route.params.value("run_id", std::string());
#ifdef __EMSCRIPTEN__
        job->provider = jsonString(route.params, "provider");
#endif
    }

    // Capture the shared_ptr BY VALUE (not &job) — see launchAgentRunV2 above.
    std::thread([&w, job, route = std::move(route)]() mutable {
        nlohmann::json result;
        std::string err;
        try {
        if (!mintCellAgentHandles(w, job, route, err)) {
            if (!err.empty()) failJobFromEscapedException(job, err);
            return;
        }

        WorkerClient::EventFn onEvent = [&job, cell = route.cell](const nlohmann::json& data) {
            consumeAgentJobEvent(job, data, /*mission=*/true, cell);
        };
        const bool ok = callAgentTurn(w, job, route, onEvent, result, err);
        if (ok) result = normalizeAgentAdminTurnResult(result, /*mission=*/true);
        std::lock_guard<std::mutex> lk(job->mtx);
        if (!ok) {
            job->error = err;
            job->errorIsCad = false;
            job->converged = false;
            if (job->stopReason.empty()) job->stopReason = transportStopReason(err);
            if (job->errorDetail.empty()) job->errorDetail = err;
        } else {
            // Online agent_admin_turn results are normalized above to the legacy mission shape;
            // both may return {ok:false,error}.
            if (result.contains("revision") && result["revision"].is_number_integer())
                job->finalRevision = result["revision"].get<int>();
            const bool preRunFail = result.contains("ok") && result["ok"].is_boolean() &&
                                    !result["ok"].get<bool>();
            if (preRunFail) {
                std::string detail = result.value("error_detail", std::string());
                if (detail.empty()) detail = result.value("error", std::string());
                if (detail.empty()) detail = err.empty() ? (route.method + " failed") : err;
                // The worker names a front-door refusal's code (demo_quota_exhausted, …) beside
                // its sentence; keep it in OMP's "(type=<code>)" form so the chat recognises it.
                const std::string errorType = result.value("error_type", std::string());
                if (!errorType.empty() && detail.find(errorType) == std::string::npos)
                    detail += " (type=" + errorType + ")";
                job->error = detail;
                job->errorDetail = detail;
                job->errorIsCad = false;
                job->converged = false;
                job->stopReason = result.value("stop_reason", std::string("provider_error"));
            } else {
                const std::string returnedRunId = result.value("run_id", std::string());
                if (!returnedRunId.empty()) job->runId = returnedRunId;
                const std::string status = result.value("status", std::string());
                std::string sr = result.value("stop_reason", std::string());
                const bool isPlanReady =
                    (status == "plan_ready") ||
                    (sr == "awaiting_plan_approval") ||
                    (sr == "needs_user_decision") ||
                    (sr == "plan_only");
                if (isPlanReady) {
                    job->planReady = true;
                    job->converged = true;  // gate, not a failure
                    if (sr.empty()) sr = "awaiting_plan_approval";
                    job->stopReason = sr;
                    nlohmann::json stash = nlohmann::json::object();
                    if (result.contains("plan")) stash["plan"] = result["plan"];
                    if (result.contains("tasks")) stash["tasks"] = result["tasks"];
                    if (result.contains("summary") && result["summary"].is_string())
                        stash["summary"] = result["summary"];
                    if (result.contains("execution_style") && result["execution_style"].is_string())
                        stash["execution_style"] = result["execution_style"];
                    else if (result.contains("structure") && result["structure"].is_string())
                        stash["execution_style"] = result["structure"];
                    std::string reason = result.value("reason", std::string());
                    if (reason.empty()) reason = result.value("verdict", std::string());
                    if (reason.empty()) reason = result.value("advisor_reason", std::string());
                    if (!reason.empty()) stash["reason"] = reason;
                    if (!stash.empty()) job->planReadyJson = stash.dump();
                    // Soft assistant text only; plan section + approve card own the UI.
                    std::string v = result.value("verdict", std::string());
                    if (v.empty()) v = result.value("summary", std::string());
                    if (v.empty()) v = reason;
                    job->missionVerdict = std::move(v);
                } else if (status == "partial") {
                    // Mixed outcomes: some tasks built, at least one failed. Keep geometry;
                    // do NOT set job->error (not a hard fail). Drain shows warning card.
                    job->missionPartial = true;
                    job->converged = false;
                    if (!sr.empty()) job->stopReason = sr;
                    // Prefer first_fail_reason; fall back to stop_reason / error fields.
                    std::string failReason = result.value("first_fail_reason", std::string());
                    if (failReason.empty()) failReason = sr;
                    if (failReason.empty()) failReason = result.value("error_detail", std::string());
                    if (failReason.empty()) failReason = result.value("error", std::string());
                    if (!failReason.empty()) job->errorDetail = failReason;
                    // Task counts — accept several field names defensively.
                    auto countField = [&](const char* a, const char* b) -> int {
                        if (result.contains(a) && result[a].is_number_integer())
                            return result[a].get<int>();
                        if (result.contains(a) && result[a].is_number())
                            return (int)result[a].get<double>();
                        if (b && result.contains(b) && result[b].is_number_integer())
                            return result[b].get<int>();
                        if (b && result.contains(b) && result[b].is_number())
                            return (int)result[b].get<double>();
                        return 0;
                    };
                    job->missionTasksCompleted = countField("tasks_completed", "completed");
                    job->missionTasksFailed = countField("tasks_failed", "failed");
                    int abandoned = countField("tasks_abandoned", "abandoned");
                    job->missionTasksTotal = job->missionTasksCompleted + job->missionTasksFailed +
                                           abandoned;
                    // Tally from tasks[] when counts missing.
                    if (job->missionTasksTotal == 0 && result.contains("tasks") &&
                        result["tasks"].is_array()) {
                        int done = 0, fail = 0, tot = 0;
                        for (const auto& t : result["tasks"]) {
                            if (!t.is_object()) continue;
                            ++tot;
                            std::string ts = t.value("status", std::string());
                            if (ts == "done" || ts == "ok" || ts == "pass") ++done;
                            else if (ts != "pending" && ts != "skipped" && ts != "abandoned")
                                ++fail;
                        }
                        job->missionTasksCompleted = done;
                        job->missionTasksFailed = fail;
                        job->missionTasksTotal = tot;
                    }
                    // Verdict line surfaces the failure reason (user-visible).
                    std::string v = result.value("verdict", std::string());
                    if (v.empty()) {
                        char buf[256];
                        int n = job->missionTasksCompleted;
                        int m = job->missionTasksTotal > 0
                                    ? job->missionTasksTotal
                                    : (n + job->missionTasksFailed);
                        if (m > 0 && !failReason.empty())
                            std::snprintf(buf, sizeof(buf),
                                          "Partially complete — %d/%d tasks built "
                                          "(first failure: %s)",
                                          n, m, failReason.c_str());
                        else if (m > 0)
                            std::snprintf(buf, sizeof(buf),
                                          "Partially complete — %d/%d tasks built", n, m);
                        else if (!failReason.empty())
                            std::snprintf(buf, sizeof(buf),
                                          "Partially complete (first failure: %s)",
                                          failReason.c_str());
                        else
                            std::snprintf(buf, sizeof(buf), "Partially complete");
                        v = buf;
                    } else if (!failReason.empty() &&
                               v.find(failReason) == std::string::npos) {
                        v += "\nFirst failure: ";
                        v += failReason;
                    }
                    job->missionVerdict = std::move(v);
                } else {
                    job->converged = (status == "done");
                    if (!sr.empty()) job->stopReason = sr;
                    std::string ed = result.value("error_detail", std::string());
                    if (ed.empty()) ed = result.value("error", std::string());
                    const std::string eh = result.value("error_human", std::string());
                    if (ed.empty()) ed = eh;
                    if (!ed.empty()) job->errorDetail = ed;
                    if (!eh.empty()) job->errorHuman = eh;
                    // Full mission failure (status failed) — surface as error so the drain
                    // doesn't treat empty verdict as a soft early-stop.
                    if (status == "failed") {
                        job->converged = false;
                        if (job->error.empty()) {
                            std::string why = !ed.empty() ? ed : sr;
                            if (why.empty()) why = "mission_failed";
                            job->error = why;
                            job->errorDetail = why;
                            // Unit failures are CAD-shaped, not app crashes.
                            job->errorIsCad = (sr == "failed" || sr == "model_failed" ||
                                              sr == "no_geometry" || sr == "no_code" ||
                                              sr == "max_iters" || sr == "decompose_failed" ||
                                              sr.empty());
                        }
                    }
                    job->missionVerdict = result.value("verdict", std::string());
                }
            }
        }
        job->ready = true;
        job->running = false;
        } catch (const std::exception& e) {
            failJobFromEscapedException(job, e.what());
        } catch (...) {
            failJobFromEscapedException(job, "unknown exception");
        }
    }).detach();
}
