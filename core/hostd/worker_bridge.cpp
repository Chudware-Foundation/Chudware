// hostd → independent, lazily-spawned services worker stdio lanes.
#include "worker_bridge.h"
#include "../../services/ipc/line_buffer.h"
#include "../../services/ipc/rpc_frame.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <cwctype>
#include <map>
#include <thread>
#include <unordered_map>
#include <vector>

#include "hostd_log.h"
#include "security/integrity.h"
#include "util/platform_paths.h"
#include "util/resource_governor.h"

namespace hostd {

std::atomic<bool> WorkerBridge::agentCreated_{false};
std::atomic<bool> WorkerBridge::generalCreated_{false};
std::atomic<bool> WorkerBridge::serviceCreated_{false};

namespace {
// Serializes child identity snapshots with reaping and generation publication.
// A peer PID cannot be recycled until its old child has been reaped.
std::mutex workerIdentityMutex;
std::uint64_t nextWorkerGeneration = 0;

// Memory one more agent turn is admitted with while other turns run. A turn on a new
// worker process starts that worker and its OMP runtime (0.5-0.75 GB in a hosted cell);
// a turn on a running worker mostly adds its runtime. CHUDWARE_AGENT_MEMORY_RESERVE_MB
// sets the new-worker figure (the running-worker figure is half); 0 turns admission off.
std::uint64_t turnMemoryReserve(bool newWorker) {
    long long mb = 768;
    if (const char* value = std::getenv("CHUDWARE_AGENT_MEMORY_RESERVE_MB"); value && *value) {
        char* end = nullptr;
        const long long parsed = std::strtoll(value, &end, 10);
        if (end != value && !*end && parsed >= 0) mb = parsed;
    }
    const std::uint64_t bytes = static_cast<std::uint64_t>(mb) << 20;
    return newWorker ? bytes : bytes / 2;
}

std::string memoryWaitMessage(std::uint64_t free, std::size_t running) {
    char text[320];
    std::snprintf(text, sizeof(text),
                  "The machine is low on memory (%llu MB free) and %zu agent%s already "
                  "running. This one will start when %s finishes.",
                  static_cast<unsigned long long>(free >> 20), running,
                  running == 1 ? " is" : "s are", running == 1 ? "it" : "one");
    return text;
}
}

struct WorkerBridge::AgentPool {
    struct Slot {
        bool reserved = false;
        bool reaping = false;
        std::string sessionId;
        std::uint64_t reservation = 0;
        std::chrono::steady_clock::time_point lastEnded = std::chrono::steady_clock::now();
    };
    struct PendingTurn {
        const nlohmann::json* params;
        nlohmann::json delegate;
        bool cancelled = false;
        bool started = false;
    };
    struct FrozenOwner {
        WorkerBridge* bridge;
        long pid;
        std::uint64_t generation;
    };
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<WorkerBridge*> extras;
    std::unordered_map<WorkerBridge*, Slot> slots;
    std::unordered_map<std::string, WorkerBridge*> owners;
    std::unordered_map<std::string, std::shared_ptr<PendingTurn>> pendingTurns;
    // Once a desktop soft drain starts, these sessions must not migrate to a
    // different worker whose new MCP sockets cannot be admitted.
    std::unordered_map<std::string, FrozenOwner> drainOwners;
    bool stopping = false;
    const int cap = [] {
        const char* value = std::getenv("CHUDWARE_AGENT_WORKERS");
        if (!value || !*value) return 4;
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end == value || *end) return 4;
        return static_cast<int>(std::clamp(parsed, 1L, 8L));
    }();
    ~AgentPool() {
        for (auto* bridge : extras) delete bridge;
    }
};

WorkerBridge::AgentPool& WorkerBridge::pool() {
    static AgentPool state;
    return state;
}

std::vector<WorkerBridge::AgentPeer> WorkerBridge::snapshotAgentPeers() {
    std::vector<AgentPeer> peers;
    auto& state = pool();
    std::lock_guard<std::mutex> poolLock(state.mutex);
    std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
    state.drainOwners.clear();
    for (const auto& [session, bridge] : state.owners) {
        const auto slot = state.slots.find(bridge);
        if (slot == state.slots.end() || slot->second.reaping) continue;
        const long pid = bridge->livePid_.load(std::memory_order_acquire);
        if (pid > 0 && bridge->processGeneration_ != 0) {
            peers.push_back({pid, bridge->processGeneration_, session, 0});
            state.drainOwners.emplace(session, AgentPool::FrozenOwner{
                bridge, pid, bridge->processGeneration_});
        }
    }
    // Anonymous turns have no durable owner entry, but their active reservation
    // must still be able to finish. It ceases to authorize when the turn ends.
    for (const auto& [bridge, slot] : state.slots) {
        if (!slot.reserved || slot.reaping || !slot.sessionId.empty()) continue;
        const long pid = bridge->livePid_.load(std::memory_order_acquire);
        if (pid > 0 && bridge->processGeneration_ != 0)
            peers.push_back({pid, bridge->processGeneration_, {}, slot.reservation});
    }
    state.changed.notify_all();
    return peers;
}

bool WorkerBridge::ownsAgentPeer(const std::vector<AgentPeer>& snapshot, long peerPid) {
    if (peerPid <= 0) return false;
    auto& state = pool();
    std::lock_guard<std::mutex> poolLock(state.mutex);
    std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
    for (const AgentPeer& peer : snapshot) {
        if (peer.pid != peerPid) continue;
        for (const auto& [bridge, slot] : state.slots) {
            if (slot.reaping || bridge->processGeneration_ != peer.generation ||
                bridge->livePid_.load(std::memory_order_acquire) != peerPid)
                continue;
            if (peer.sessionId.empty()) {
                if (slot.reserved && slot.sessionId.empty() &&
                    slot.reservation == peer.reservation) return true;
            } else {
                const auto owner = state.owners.find(peer.sessionId);
                if (owner != state.owners.end() && owner->second == bridge) return true;
            }
        }
    }
    return false;
}

// Registry lifetime is independent of request threads. A request holds its generation
// alive after revocation removes it from the registry, so reservations never dangle.
struct WorkerBridge::ActorLanes {
    AgentPool state;
    WorkerBridge* primary;
    WorkerBridge* general;
    const nlohmann::json identity;
    explicit ActorLanes(const nlohmann::json& ctx)
        : primary(new WorkerBridge(true, false, ctx)),
          general(new WorkerBridge(false, false, ctx)), identity(ctx) {}
    ~ActorLanes() { delete primary; delete general; }
};

struct WorkerBridge::ActorRegistry {
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<ActorLanes>> lanes;
    std::unordered_map<std::string, int64_t> revokedEpochs;
    bool stopping = false;
};

WorkerBridge::ActorRegistry& WorkerBridge::actorRegistry() {
    static ActorRegistry registry;
    return registry;
}

std::shared_ptr<WorkerBridge::ActorLanes> WorkerBridge::actorLanes(
    const nlohmann::json& ctx, bool create, std::string& err) {
#ifdef _WIN32
    // Actor cells require the POSIX sandbox; never launch them as desktop workers.
    err = "cell workers are unsupported on Windows";
    return {};
#endif
    if (!ctx.is_object() || ctx.value("cell", false) != true ||
        !ctx.contains("workspace_key") || !ctx["workspace_key"].is_string() ||
        !ctx.contains("actor_key") || !ctx["actor_key"].is_string() ||
        !ctx.contains("actor_hex") || !ctx["actor_hex"].is_string() ||
        !ctx.contains("epoch") || !ctx["epoch"].is_number_integer()) {
        err = "invalid cell worker context";
        return {};
    }
    const auto workspace = ctx["workspace_key"].get<std::string>();
    const auto actor = ctx["actor_key"].get<std::string>();
    const auto hex = ctx["actor_hex"].get<std::string>();
    if (workspace.empty() || actor.empty() || workspace.find('\0') != std::string::npos ||
        actor.find('\0') != std::string::npos || hex.size() != 32 ||
        !std::all_of(hex.begin(), hex.end(), [](unsigned char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        })) {
        err = "invalid cell worker identity";
        return {};
    }
    const std::string key = workspace + '\0' + actor;
    const int64_t epoch = ctx["epoch"].get<int64_t>();
    auto& registry = actorRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    if (registry.stopping) { err = "worker bridge stopping"; return {}; }
    const auto revoked = registry.revokedEpochs.find(key);
    if (revoked != registry.revokedEpochs.end() && epoch <= revoked->second) {
        err = "revoked";
        return {};
    }
    const auto found = registry.lanes.find(key);
    if (found != registry.lanes.end()) {
        if (found->second->identity["epoch"] != ctx["epoch"] ||
            found->second->identity["actor_hex"] != ctx["actor_hex"]) {
            err = "revoked";
            return {};
        }
        return found->second;
    }
    if (!create) return {};
    auto lanes = std::make_shared<ActorLanes>(ctx);
    registry.lanes.emplace(key, lanes);
    return lanes;
}

void WorkerBridge::stopActorLanes(const std::shared_ptr<ActorLanes>& lanes) {
    std::vector<WorkerBridge*> bridges{lanes->primary, lanes->general};
    {
        std::lock_guard<std::mutex> lock(lanes->state.mutex);
        lanes->state.stopping = true;
        bridges.insert(bridges.end(), lanes->state.extras.begin(), lanes->state.extras.end());
        // Set every stop flag before waiting for any child. No lost call may respawn.
        for (auto* bridge : bridges) bridge->stopping_.store(true, std::memory_order_release);
    }
    lanes->state.changed.notify_all();
    std::vector<std::thread> stops;
    for (auto* bridge : bridges) stops.emplace_back([bridge] { bridge->stop(); });
    for (auto& thread : stops) thread.join();
}

void WorkerBridge::revokeActor(const std::string& actorKey,
                                const std::string& workspaceKey, std::int64_t revokedThrough) {
    std::vector<std::shared_ptr<ActorLanes>> retired;
    auto& registry = actorRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        // A request admitted before revocation may not have reached dispatch yet.
        // Tombstone its epoch even if no worker generation was ever constructed.
        if (!workspaceKey.empty() && revokedThrough >= 0) {
            auto& tombstone = registry.revokedEpochs[workspaceKey + '\0' + actorKey];
            tombstone = std::max(tombstone, revokedThrough);
        }
        for (auto it = registry.lanes.begin(); it != registry.lanes.end(); ++it) {
            if (it->second->identity["actor_key"] != actorKey ||
                it->second->identity["workspace_key"] != workspaceKey ||
                it->second->identity["epoch"].get<int64_t>() > revokedThrough) continue;
            auto& tombstone = registry.revokedEpochs[it->first];
            tombstone = std::max(tombstone, it->second->identity["epoch"].get<int64_t>());
            auto lanes = it->second;
            {
                std::lock_guard<std::mutex> poolLock(lanes->state.mutex);
                lanes->state.stopping = true;
                lanes->primary->stopping_.store(true, std::memory_order_release);
                lanes->general->stopping_.store(true, std::memory_order_release);
                for (auto* extra : lanes->state.extras)
                    extra->stopping_.store(true, std::memory_order_release);
            }
            lanes->state.changed.notify_all();
            retired.push_back(std::move(lanes));
        }
    }
    for (const auto& lanes : retired) stopActorLanes(lanes);
    // Do not admit a fresh epoch until the old processes finish flushing their
    // actor-private session state.
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (auto it = registry.lanes.begin(); it != registry.lanes.end();) {
        if (std::find(retired.begin(), retired.end(), it->second) != retired.end())
            it = registry.lanes.erase(it);
        else ++it;
    }
}

WorkerBridge& WorkerBridge::agent() {
    static WorkerBridge bridge(true);
    agentCreated_.store(true, std::memory_order_release);
    return bridge;
}

WorkerBridge& WorkerBridge::service() {
    static WorkerBridge bridge(false, false, nlohmann::json::object(), /*serviceLane=*/true);
    serviceCreated_.store(true, std::memory_order_release);
    return bridge;
}

WorkerBridge& WorkerBridge::general() {
    static WorkerBridge bridge(false);
    generalCreated_.store(true, std::memory_order_release);
    return bridge;
}

bool WorkerBridge::isAgentMethod(const std::string& method) {
    // Reviewed against worker_main._METHODS registrations. These families share
    // OMP sessions, the agent prompt cache, subscription login progress,
    // benchmark subprocesses, or agent/subagent/DAG control state. The only
    // non-family exceptions are the control endpoint and trigger rule creation.
    // (isServiceMethod carves the session-free calls out for the desktop; actor cells keep
    // every method here, on their own primary.)
    // office_extract and all other registered worker families (PLM, printer,
    // parts, reveng, sim, deliverables, run_model, prompts) use general.
    static constexpr const char* agentPrefixes[] = {
        "agent_", "omp_", "session_", "subscription_", "skills_",
        "triggers_", "packs_", "ai_roles_", "bench_",
        "memory_", "subagent_", "dag_", "ai_prompt_", "ai_tool_",
    };
    if (method == "worker_control_info" || method == "rule_create")
        return true;
    // The sub-agent registry methods are served by the general lane so the GUI's Current Run
    // roster, transcript and Steer/Pause/Resume/Terminate keep working while a turn holds
    // its agent worker for hours (registry sub-agents only exist during such a turn). Invariant
    // that makes this safe: services/agent/subagent_rpc.py serves all five purely from the
    // on-disk registry (services/agent/subagent_registry.py) with no in-memory agent-lane state —
    // metadata is replaced atomically and every read-modify-write of it holds the per-session
    // cross-process lock (_update_meta), because the runners writing the same records live in
    // the agent-lane worker; transcript/steer logs are O_APPEND with torn lines skipped. Keep
    // this list explicit: a new subagent_* method goes here only if it keeps that invariant.
    static constexpr const char* generalSubagentMethods[] = {
        "subagent_list", "subagent_transcript", "subagent_steer", "subagent_control",
        "subagent_terminate",
    };
    for (const char* name : generalSubagentMethods)
        if (method == name) return false;
    // A cell's opaque run/session handles live in the actor's on-disk registry
    // (services/agent/request_context.py, handles.sqlite), with no agent-lane state. Minting
    // them on the agent lane refused every new turn with worker_lane_busy for as long as any
    // turn, including an abandoned one still being stopped, held the actor's agent worker.
    if (method == "agent_handles_new") return false;
    for (const char* prefix : agentPrefixes)
        if (method.compare(0, std::strlen(prefix), prefix) == 0)
            return true;
    return false;
}

bool WorkerBridge::isServiceMethod(const std::string& method) {
    // Calls the GUI polls and the user triggers while an agent turn holds the agent lane
    // (provider and model discovery, sign-in/out and key save, model assignments, subscription
    // accounts and usage, skills). A turn occupies its worker's stdio for hours, and every
    // other call on that worker is refused at once, so these must not share it.
    //
    // Invariant that makes the move safe: none of them reads or writes an in-memory agent
    // session. The OMP auth/catalog calls go to the shared no-session OMP service process
    // (a separate process from every session's runtime, so credentials already cross processes
    // through the on-disk auth store); ai_roles_* and skills_* read and write config.json and
    // the skills trees (prompt_cache.fingerprint is the cross-process invalidation backstop);
    // subscription_* keeps its live login progress in ONE worker, so EVERY subscription_*
    // method must be listed together — never split the family. Methods that touch a session
    // (omp_session_stats, omp_export_session, session_*, agent_*) stay on the agent lane and
    // follow their conversation's worker. Keep this list explicit: a new method joins it only
    // if it keeps the invariant.
    static constexpr const char* exactNames[] = {
        "omp_provider_list", "omp_auth_state", "omp_set_key", "omp_remove_key",
        "omp_logout_accounts", "omp_logout", "omp_login", "omp_models_list",
        "omp_config_get", "omp_config_set", "omp_test_connection", "omp_runtime_status", "ai_roles_get", "ai_roles_set",
    };
    for (const char* name : exactNames)
        if (method == name) return true;
    static constexpr const char* prefixes[] = {"subscription_", "skills_"};
    for (const char* prefix : prefixes)
        if (method.compare(0, std::strlen(prefix), prefix) == 0) return true;
    return false;
}

WorkerBridge& WorkerBridge::forMethod(const std::string& method) {
    if (isServiceMethod(method)) return service();
    return isAgentMethod(method) ? agent() : general();
}

void WorkerBridge::shutdownIfCreated() {
    std::vector<std::shared_ptr<ActorLanes>> cells;
    auto& registry = actorRegistry();
    {
        std::lock_guard<std::mutex> lock(registry.mutex);
        registry.stopping = true;
        for (const auto& entry : registry.lanes) cells.push_back(entry.second);
        registry.lanes.clear();
    }
    for (const auto& lanes : cells) stopActorLanes(lanes);
    auto& state = pool();
    std::vector<WorkerBridge*> extras;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.stopping = true;
        extras = state.extras;
    }
    state.changed.notify_all();
    std::vector<std::thread> stops;
    stops.reserve(extras.size());
    for (auto* bridge : extras) stops.emplace_back([bridge] { bridge->stop(); });
    if (agentCreated_.load(std::memory_order_acquire)) agent().stop();
    if (generalCreated_.load(std::memory_order_acquire)) general().stop();
    if (serviceCreated_.load(std::memory_order_acquire)) service().stop();
    for (auto& thread : stops) thread.join();
}

void WorkerBridge::reapIdleWorkers() {
    std::vector<std::shared_ptr<ActorLanes>> actors;
    {
        auto& registry = actorRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        if (registry.stopping) return;
        for (const auto& [key, lanes] : registry.lanes) actors.push_back(lanes);
    }
    for (const auto& lanes : actors) reapIdleExtras(lanes->state);
    if (agentCreated_.load(std::memory_order_acquire)) reapIdleExtras(pool());
}

WorkerBridge::Activity WorkerBridge::activity() {
    Activity result;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    auto visit = [&](WorkerBridge* bridge, AgentPool* state) {
        std::unique_lock<std::mutex> poolLock;
        if (state) {
            poolLock = std::unique_lock<std::mutex>(state->mutex);
            const auto slot = state->slots.find(bridge);
            if (slot != state->slots.end() && (slot->second.reserved || slot->second.reaping)) {
                ++result.busy;
                return;
            }
        }
        std::unique_lock<std::timed_mutex> lane(bridge->mtx_, std::try_to_lock);
        if (poolLock.owns_lock()) poolLock.unlock();
        if (!lane.owns_lock()) { ++result.busy; return; }
        if (!bridge->running_) return;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) { ++result.unknown; return; }
        std::uint64_t active = 0;
        bool complete = false;
        try { complete = bridge->activityLocked(active, static_cast<int>(remaining)); } catch (...) {}
        if (active > static_cast<std::uint64_t>(INT64_MAX) - result.background) {
            result.background = static_cast<std::uint64_t>(INT64_MAX);
            complete = false;
        } else result.background += active;
        if (!complete) ++result.unknown;
    };
    // Retain generation ownership without holding the registry during stdio I/O.
    std::vector<std::shared_ptr<ActorLanes>> actors;
    {
        auto& registry = actorRegistry();
        std::lock_guard<std::mutex> lock(registry.mutex);
        for (const auto& [key, lanes] : registry.lanes) actors.push_back(lanes);
    }
    for (const auto& lanes : actors) {
        visit(lanes->primary, &lanes->state);
        visit(lanes->general, nullptr);
        std::vector<WorkerBridge*> extras;
        {
            std::lock_guard<std::mutex> lock(lanes->state.mutex);
            extras = lanes->state.extras;
        }
        for (auto* bridge : extras) visit(bridge, &lanes->state);
    }
    if (agentCreated_.load(std::memory_order_acquire)) visit(&agent(), &pool());
    if (generalCreated_.load(std::memory_order_acquire)) visit(&general(), nullptr);
    if (serviceCreated_.load(std::memory_order_acquire)) visit(&service(), nullptr);
    std::vector<WorkerBridge*> extras;
    {
        auto& state = pool();
        std::lock_guard<std::mutex> lock(state.mutex);
        extras = state.extras;
    }
    for (auto* bridge : extras) visit(bridge, &pool());
    return result;
}

void WorkerBridge::reapIdleExtras(AgentPool& state) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    for (;;) {
        if (std::chrono::steady_clock::now() >= deadline) return;
        WorkerBridge* idle = nullptr;
        std::unique_lock<std::timed_mutex> laneLock;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (state.stopping) return;
            const auto now = std::chrono::steady_clock::now();
            for (auto* bridge : state.extras) {
                auto& slot = state.slots.at(bridge);
                const bool drainOwner = std::any_of(
                    state.drainOwners.begin(), state.drainOwners.end(),
                    [bridge](const auto& entry) { return entry.second.bridge == bridge; });
                if (drainOwner) continue;
                if (slot.reserved || slot.reaping ||
                    now - slot.lastEnded <= std::chrono::minutes(10))
                    continue;
                laneLock = std::unique_lock<std::timed_mutex>(bridge->mtx_, std::try_to_lock);
                if (!laneLock.owns_lock()) continue;
                slot.lastEnded = now;
                slot.reaping = true;
                idle = bridge;
                break;
            }
        }
        if (!idle) return;
        // Its conversations stay owned until the child has exited: the stopping worker's
        // OMP processes write their session files on the way out, and another worker
        // resuming one of them before that write would fork its history.
        std::uint64_t active = 0;
        bool safe = !idle->running_;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (!safe && remaining > 0) try {
            safe = idle->activityLocked(active, static_cast<int>(remaining)) && active == 0;
        } catch (...) {}
        if (safe) idle->stopChildLocked();
        laneLock.unlock();
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.slots.at(idle).reaping = false;
            if (safe) for (auto it = state.owners.begin(); it != state.owners.end();) {
                if (it->second == idle) it = state.owners.erase(it);
                else ++it;
            }
        }
        state.changed.notify_all();
    }
}

void WorkerBridge::releaseTurn(AgentPool& state, WorkerBridge* bridge) {
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        auto& slot = state.slots.at(bridge);
        slot.reserved = false;
        slot.sessionId.clear();
        slot.lastEnded = std::chrono::steady_clock::now();
    }
    // No reaping here: this runs before the finished turn's reply is sent, and stopping
    // an idle worker can take seconds. The next turn's selection reaps instead.
    state.changed.notify_all();
}

bool WorkerBridge::dispatch(const std::string& method, const nlohmann::json& params,
                            nlohmann::json& result, std::string& err, int timeoutMs,
                            const EventFn& onEvent, const nlohmann::json& ctx) {
    std::shared_ptr<ActorLanes> lanes;
    if (ctx.is_object() && ctx.value("cell", false)) {
        lanes = actorLanes(ctx, true, err);
        if (!lanes) {
            result = nlohmann::json{{"code", err == "revoked" ? "revoked" : "cell_refused"},
                                    {"message", err}};
            return false;
        }
    }
    WorkerBridge& primary = lanes ? (isAgentMethod(method) ? *lanes->primary : *lanes->general)
                                  : forMethod(method);
    if (!primary.agentLane_)
        return primary.call(method, params, result, err, timeoutMs, onEvent, ctx);
    std::string sid;
    if (params.is_object()) {
        const auto it = params.find("session_id");
        if (it != params.end() && it->is_string()) sid = it->get<std::string>();
    }
    auto& state = lanes ? lanes->state : pool();
    if (method != "agent_admin_turn") {
        WorkerBridge* bridge = &primary;
        if (!sid.empty() && method != "worker_control_info" && method != "rule_create") {
            std::lock_guard<std::mutex> lock(state.mutex);
            const auto owner = state.owners.find(sid);
            if (owner != state.owners.end()) bridge = owner->second;
        }
        return bridge->call(method, params, result, err, timeoutMs, onEvent, ctx);
    }
    const auto rid = params.find("run_id");
    if (rid == params.end() || !rid->is_string() || rid->get_ref<const std::string&>().empty()) {
        err = "agent_admin_turn requires a non-empty run_id";
        return false;
    }
    const std::string runId = rid->get<std::string>();
    auto pending = std::make_shared<AgentPool::PendingTurn>();
    pending->params = &params;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (!state.pendingTurns.emplace(runId, pending).second) {
            err = "agent run_id is already active";
            result = {{"code", "run_id_busy"}, {"message", err}};
            return false;
        }
    }
    struct PendingGuard {
        AgentPool& state;
        const std::string& id;
        ~PendingGuard() {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.pendingTurns.erase(id);
        }
    } pendingGuard{state, runId};
    const auto cancelledBeforeStart = [&] {
        result = {{"ok", true}, {"turn", {{"success", false}, {"cancelled", true},
                  {"outcome", "cancelled"}, {"stop_reason", "cancelled"},
                  {"run_id", runId}, {"session_id", sid}}}};
        if (pending->delegate.is_object()) {
            result["turn"]["reason"] = "manager_stop";
            result["turn"]["stop_reason"] = "manager_stop";
            result["turn"]["control_delegate"] = pending->delegate;
        }
        return true;
    };

    const bool maintenance = params.contains("compact") && params["compact"].is_object();
    if (timeoutMs == 0) timeoutMs = lanes ? -1 : 120000;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs);
    reapIdleExtras(state);
    WorkerBridge* chosen = nullptr;
    // A conversation's live OMP runtime must exist in ONE worker. When its owner is busy
    // with another conversation, the turn moves to a free worker only after the owner has
    // released (disposed) its idle runtime; otherwise both would append to one session file
    // from different leaves and fork the history. Owner unreachable -> wait for ordinary
    // turns, but refuse maintenance before queueing it behind an unbounded run.
    bool ownerOnly = false;
    bool memoryNoticeSent = false;
    for (;;) {
        WorkerBridge* previousOwner = nullptr;
        {
            std::unique_lock<std::mutex> lock(state.mutex);
            state.slots.try_emplace(&primary);
            for (;;) {
                if (pending->cancelled) return cancelledBeforeStart();
                if (state.stopping) {
                    err = "worker bridge stopping";
                    return false;
                }
                chosen = nullptr;
                previousOwner = nullptr;
                bool waitForOwner = false;
                // Memory admission: while other turns run, a turn starts only when the
                // machine (or its cgroup) can still hold it. Queueing it lets a running turn
                // finish; spawning it would let the kernel OOM-kill a worker or a runtime.
                // A lone turn is always admitted, so the queue always drains.
                std::size_t running = 0;
                for (const auto& [bridge, slot] : state.slots) running += slot.reserved;
                std::uint64_t memoryFree = UINT64_MAX;
                auto memoryAdmits = [&](bool newWorker) {
                    const std::uint64_t reserve = turnMemoryReserve(newWorker);
                    if (running == 0 || reserve == 0) return true;
                    memoryFree = chudware::governor::uncommitted_bytes();
                    return memoryFree == UINT64_MAX || memoryFree >= reserve;
                };
                bool memoryWait = false;
                const auto owner = sid.empty() ? state.owners.end() : state.owners.find(sid);
                const auto frozen = state.drainOwners.find(sid);
                if (frozen != state.drainOwners.end()) {
                    if (owner == state.owners.end() || owner->second != frozen->second.bridge) {
                        err = "agent session changed worker during a stale-binary drain";
                        result = {{"code", "daemon_draining"}, {"reason", "stale_binary"},
                                  {"message", err}};
                        return false;
                    }
                    std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
                    if (owner->second->livePid_.load(std::memory_order_acquire) != frozen->second.pid ||
                        owner->second->processGeneration_ != frozen->second.generation) {
                        err = "agent session's worker ended during a stale-binary drain";
                        result = {{"code", "daemon_draining"}, {"reason", "stale_binary"},
                                  {"message", err}};
                        return false;
                    }
                }
                if (owner != state.owners.end()) {
                    const auto& slot = state.slots.at(owner->second);
                    if (!slot.reserved && !slot.reaping) {
                        if (memoryAdmits(false)) chosen = owner->second;
                        else memoryWait = waitForOwner = true;
                    }
                    else waitForOwner = frozen != state.drainOwners.end() ||
                                        ownerOnly || slot.reaping || slot.sessionId == sid;
                    if (!chosen && !waitForOwner) previousOwner = owner->second;
                }
                if (!chosen && !waitForOwner) {
                    auto available = [&](WorkerBridge* bridge) {
                        const auto& slot = state.slots.at(bridge);
                        return !slot.reserved && !slot.reaping;
                    };
                    if (available(&primary)) chosen = &primary;
                    else {
                        for (auto* bridge : state.extras)
                            if (available(bridge)) {
                                chosen = bridge;
                                break;
                            }
                    }
                    const bool spawn = !chosen &&
                                       state.extras.size() + 1 < static_cast<size_t>(state.cap);
                    if ((chosen || spawn) && !memoryAdmits(spawn)) {
                        chosen = nullptr;
                        memoryWait = true;
                    } else if (spawn) {
                        chosen = new WorkerBridge(true, true, lanes ? lanes->identity
                                                                  : nlohmann::json::object());
                        state.extras.push_back(chosen);
                        state.slots.try_emplace(chosen);
                    }
                }
                if (chosen) {
                    auto& slot = state.slots.at(chosen);
                    slot.reserved = true;
                    if (++slot.reservation == 0) ++slot.reservation;
                    slot.sessionId = sid;
                    if (!sid.empty()) state.owners[sid] = chosen;
                    break;
                }
                const std::string memoryMessage =
                    memoryWait ? memoryWaitMessage(memoryFree, running) : std::string();
                if (memoryWait && !maintenance) {
                    if (!memoryNoticeSent && onEvent) {
                        memoryNoticeSent = true;
                        log().line("worker_bridge: turn %s queued for memory (%llu MB free, "
                                   "%zu running)", runId.c_str(),
                                   static_cast<unsigned long long>(memoryFree >> 20), running);
                        const nlohmann::json notice{{"kind", "status"}, {"phase", "notice"},
                                                    {"text", memoryMessage},
                                                    {"run_id", runId}, {"session_id", sid}};
                        lock.unlock();
                        onEvent(notice);
                        lock.lock();
                        continue;
                    }
                    // Memory also frees when a solve or another process ends, which does
                    // not signal this pool: look again every few seconds.
                    auto wake = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                    if (timeoutMs >= 0 && deadline < wake) wake = deadline;
                    state.changed.wait_until(lock, wake);
                    if (timeoutMs >= 0 && std::chrono::steady_clock::now() >= deadline) {
                        err = memoryMessage;
                        result = nlohmann::json{{"code", "memory_low"}, {"message", err}};
                        return false;
                    }
                    continue;
                }
                if (maintenance) {
                    if (memoryWait) {
                        err = "Compaction not started: the machine is low on memory while " +
                              std::to_string(running) + " agent run" +
                              (running == 1 ? " is" : "s are") +
                              " in progress. Try again after a run finishes.";
                        result = nlohmann::json{{"code", "memory_low"}, {"message", err}};
                        return false;
                    }
                    err = waitForOwner
                              ? "Compaction not started: this conversation's agent is busy. "
                                "Let its current run finish or stop it before compacting."
                              : "Compaction not started: all agent workers are busy. "
                                "Try again after a run finishes.";
                    result = nlohmann::json{{"code", "worker_lane_busy"}, {"message", err}};
                    return false;
                }
                if (timeoutMs < 0) state.changed.wait(lock);
                else if (state.changed.wait_until(lock, deadline) == std::cv_status::timeout) {
                    err = "worker lane busy (agent turn in progress)";
                    result = nlohmann::json{{"code", "worker_lane_busy"}, {"message", err}};
                    return false;
                }
            }
        }
        if (!previousOwner) break;
        std::string releaseErr;
        if (previousOwner->releaseSession(sid, releaseErr, ctx)) break;
        log().line("worker_bridge: session %s not released by its worker (%s); waiting for it",
                   sid.c_str(), releaseErr.c_str());
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            auto& slot = state.slots.at(chosen);
            slot.reserved = false;
            slot.sessionId.clear();
            state.owners[sid] = previousOwner;
        }
        state.changed.notify_all();
        ownerOnly = true;
    }
    struct TurnReservation {
        AgentPool& state;
        WorkerBridge* bridge;
        ~TurnReservation() { WorkerBridge::releaseTurn(state, bridge); }
    } reservation{state, chosen};
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (pending->cancelled) return cancelledBeforeStart();
    }
    auto admitTurn = [&] {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (pending->cancelled) return false;
        pending->started = true;
        return true;
    };
    const bool called = chosen->call(method, params, result, err, timeoutMs, onEvent, ctx, admitTurn);
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (pending->cancelled && !pending->started) return cancelledBeforeStart();
    }
    return called;
}

}  // namespace hostd

#ifdef _WIN32
#include "../../services/ipc/ipc_windows_local.h"
#include "../../services/worker/worker_client.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "util/parent_death.h"
#endif

namespace hostd {

using nlohmann::json;

namespace {

// setDaemonIdentity: written once at daemon start, read when a worker is spawned.
std::string daemonBin;
std::string daemonKey;

std::string nativeUtf8(const std::filesystem::path::string_type& value) {
#ifdef _WIN32
    if (value.empty()) return {};
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (!length) throw std::runtime_error("worker UTF-16 conversion failed");
    std::string result(static_cast<std::size_t>(length), '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), length, nullptr, nullptr))
        throw std::runtime_error("worker UTF-16 conversion failed");
    return result;
#else
    return value;
#endif
}

std::string envOr(const char* key, const std::string& def) {
#ifdef _WIN32
    const std::wstring name(key, key + std::strlen(key));
    const DWORD size = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
    if (size) {
        std::wstring value(size, L'\0');
        const DWORD count = GetEnvironmentVariableW(name.c_str(), value.data(), size);
        if (count && count < size) {
            value.resize(count);
            return nativeUtf8(value);
        }
    }
#else
    if (const char* v = std::getenv(key); v && *v) return std::string(v);
#endif
    return def;
}

#ifndef _WIN32
std::string homeDir() {
    if (const char* h = std::getenv("HOME"); h && *h) return std::string(h);
    return std::string();
}
#endif

#ifdef CHUDWARE_DEVELOPER_BUILD
// Developer worker cwd: CHUDWARE_REPO, else the source checkout this binary runs
// from, else ".".
std::string developerRepoRoot() {
    if (std::string env = envOr("CHUDWARE_REPO", ""); !env.empty()) return env;
    const auto root = chudware::platform::developerSourceRoot();
    return root.empty() ? std::string(".") : nativeUtf8(root.native());
}
#endif

bool fileExists(const std::string& p) {
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::u8path(p), ec);
}


std::string adjacentWorkerBinary(std::string& err) {
    const std::string executable = chudware::platform::executablePath();
    if (executable.empty()) {
        err = "could not resolve the current executable path";
        return {};
    }
#ifdef _WIN32
    // In the sidecars folder it shares with the MCP server (packaging/windows/build_sidecars.ps1).
    const auto name = std::filesystem::path("sidecars") / "chudware-worker.exe";
#else
    const std::filesystem::path name = "chudware-worker";
#endif
    std::error_code ec;
    const auto candidate = std::filesystem::weakly_canonical(
        std::filesystem::u8path(executable).parent_path() / name, ec);
    if (ec) {
        err = "could not canonicalize adjacent worker path";
        return {};
    }
    return nativeUtf8(candidate.native());
}

bool sameCanonicalPath(const std::string& left, const std::string& right) {
    std::error_code leftEc, rightEc;
    const auto canonicalLeft = std::filesystem::weakly_canonical(std::filesystem::u8path(left), leftEc);
    const auto canonicalRight = std::filesystem::weakly_canonical(std::filesystem::u8path(right), rightEc);
    return !leftEc && !rightEc && canonicalLeft == canonicalRight;
}

constexpr size_t kControlRequestLimit = 64 * 1024;
constexpr size_t kControlResponseLimit = 256 * 1024;
constexpr auto kControlTimeout = std::chrono::milliseconds(2500);
// release stops a live OMP process, which flushes its session file before exiting.
constexpr auto kReleaseTimeout = std::chrono::milliseconds(15000);

void wipeString(std::string& value) {
    volatile char* p = value.empty() ? nullptr : value.data();
    for (size_t i = 0; i < value.size(); ++i) p[i] = 0;
    value.clear();
}

bool validControlToken(const std::string& token) {
    return token.size() == 64 &&
           std::all_of(token.begin(), token.end(), [](unsigned char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

struct SensitiveLine {
    std::string value;
    ~SensitiveLine() { wipeString(value); }
};

bool validControlInfo(const std::string& transport, const std::string& endpoint,
                      const std::string& token) {
    if (!validControlToken(token)) return false;
#ifdef _WIN32
    // Reuse the GUI worker's native endpoint/token validation.
    json value{{"transport", transport}, {"endpoint", endpoint}, {"token", token}};
    chudware::worker::detail::ControlInfo parsed;
    std::string err;
    const bool valid = chudware::worker::detail::parseControlInfo(value, true, parsed, err);
    wipeString(value["token"].get_ref<std::string&>());
    wipeString(parsed.token);
    return valid;
#else
    if (!validControlToken(token) || transport != "unix" || endpoint.empty() ||
        endpoint.front() != '/' || endpoint.size() > 103)
        return false;
    return std::none_of(endpoint.begin(), endpoint.end(), [](unsigned char c) {
        return c < 0x20 || c == 0x7f;
    });
#endif
}

#ifndef _WIN32
// waitpid(pid, &status, WNOHANG) for a worker that may have crashed, which also kills what is
// left of its process group: helpers it started must not outlive it (on Windows the job object
// does this). The group is signalled while the dead worker is still uncollected, because until
// then its pid, and so the group's id, cannot be given to anything else.
pid_t reapCrashedWorker(pid_t pid, int& status) {
    siginfo_t ended{};
    if (::waitid(P_PID, static_cast<id_t>(pid), &ended, WEXITED | WNOHANG | WNOWAIT) != 0) return -1;
    if (ended.si_pid != pid) return 0;  // still running
    ::kill(-pid, SIGKILL);
    return ::waitpid(pid, &status, WNOHANG);
}

// The caller owns the worker's lane and is the sole waitpid owner. Every worker leads its
// own process group (spawn setpgid). Bounded: a worker wedged in interpreter finalization
// ignores SIGTERM, and an unbounded waitpid there wedged hostd's drain exit (2026-10-26).
void terminateWorkerProcess(pid_t pid) {
    ::kill(-pid, SIGTERM);
    ::kill(pid, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t reaped = ::waitpid(pid, nullptr, WNOHANG);
        if (reaped == pid || (reaped < 0 && errno == ECHILD)) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(-pid, SIGKILL);
    ::kill(pid, SIGKILL);
    while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
}

int remainingMs(const std::chrono::steady_clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    if (left <= 0) return 0;
    return static_cast<int>(std::min<long long>(left, 2500));
}

bool waitSocket(int fd, short events,
                const std::chrono::steady_clock::time_point deadline) {
    for (;;) {
        const int timeout = remainingMs(deadline);
        if (timeout <= 0) return false;
        pollfd pfd{fd, events, 0};
        const int rc = ::poll(&pfd, 1, timeout);
        if (rc > 0) return (pfd.revents & events) != 0;
        if (rc == 0) return false;
        if (errno != EINTR) return false;
    }
}
#endif

bool sendControlRequest(const std::string& transport, const std::string& endpoint,
                        const std::string& token, const std::string& action,
                        const json& params, json& result, std::string& err,
                        const json& ctx,
                        std::chrono::milliseconds timeout = kControlTimeout) {
    result = json::object();
    err.clear();
    if (!validControlInfo(transport, endpoint, token) ||
        (action != "cancel" && action != "steer" && action != "withdraw_steer" &&
         action != "answer" && action != "status" && action != "release" && action != "apply_compaction_policy") ||
        !params.is_object()) {
        err = "worker control information is invalid";
        return false;
    }
    SensitiveLine request;
    std::string paramsText;
    try {
        paramsText = params.dump();
        request.value.reserve(token.size() + action.size() + paramsText.size() + 40);
        request.value = "{\"token\":\"";
        request.value += token;
        request.value += "\",\"action\":\"";
        request.value += action;
        request.value += "\",\"params\":";
        request.value += paramsText;
        if (!ctx.empty()) {
            request.value += ",\"ctx\":";
            request.value += ctx.dump();
        }
        request.value += "}\n";
    } catch (...) {
        err = "worker control params are not serializable";
        return false;
    }
    if (request.value.size() > kControlRequestLimit) {
        err = "worker control request exceeded limit";
        return false;
    }

    std::string response;
#ifdef _WIN32
    if (!chudware_ipc::exchangeLocalPipe(endpoint, request.value, response,
            kControlResponseLimit, static_cast<int>(timeout.count()), err)) return false;
#else
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        err = "worker control socket failed";
        return false;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        ::close(fd);
        err = "worker control socket setup failed";
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, endpoint.data(), endpoint.size());
    address.sun_path[endpoint.size()] = '\0';
    const int connected =
        ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (connected != 0) {
        if (errno != EINPROGRESS || !waitSocket(fd, POLLOUT, deadline)) {
            ::close(fd);
            err = "worker control connect failed";
            return false;
        }
        int socketError = 0;
        socklen_t errorSize = sizeof(socketError);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &errorSize) != 0 ||
            socketError != 0) {
            ::close(fd);
            err = "worker control connect failed";
            return false;
        }
    }

    size_t sent = 0;
    while (sent < request.value.size()) {
        if (!waitSocket(fd, POLLOUT, deadline)) {
            ::close(fd);
            err = "worker control send timed out";
            return false;
        }
#ifdef MSG_NOSIGNAL
        const ssize_t count =
            ::send(fd, request.value.data() + sent, request.value.size() - sent,
                   MSG_NOSIGNAL);
#else
        const ssize_t count =
            ::send(fd, request.value.data() + sent, request.value.size() - sent, 0);
#endif
        if (count > 0) {
            sent += static_cast<size_t>(count);
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            continue;
        ::close(fd);
        err = "worker control send failed";
        return false;
    }

    for (;;) {
        const size_t newline = response.find('\n');
        if (newline != std::string::npos) {
            if (newline > kControlResponseLimit) {
                ::close(fd);
                err = "worker control response exceeded limit";
                return false;
            }
            response.resize(newline);
            break;
        }
        if (response.size() > kControlResponseLimit) {
            ::close(fd);
            err = "worker control response exceeded limit";
            return false;
        }
        if (!waitSocket(fd, POLLIN, deadline)) {
            ::close(fd);
            err = "worker control response timed out";
            return false;
        }
        char chunk[4096];
        const ssize_t count = ::recv(fd, chunk, sizeof(chunk), 0);
        if (count > 0) {
            response.append(chunk, static_cast<size_t>(count));
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            continue;
        ::close(fd);
        err = "worker control response closed";
        return false;
    }
    ::close(fd);
#endif

    if (response.find(token) != std::string::npos) {
        err = "worker control response exposed authentication material";
        return false;
    }
    json decoded;
    try {
        decoded = json::parse(response);
    } catch (...) {
        err = "worker control response was invalid";
        return false;
    }
    if (!decoded.is_object()) {
        err = "worker control response was invalid";
        return false;
    }
    const auto ok = decoded.find("ok");
    if (ok == decoded.end() || !ok->is_boolean()) {
        err = "worker control response was invalid";
        return false;
    }
    if (!ok->get<bool>()) {
        err = "worker control request failed";
        return false;
    }
    const auto it = decoded.find("result");
    if (it == decoded.end() || !it->is_object()) {
        err = "worker control response was invalid";
        return false;
    }
    result = *it;
    return true;
}

// The kernel's OOM-kill count for this daemon's cgroup and everything under it (cgroup
// v2 memory.events is hierarchical), or -1 when it cannot be read. A worker that vanishes
// while this rose was killed for memory, which the turn's error then says.
long long cgroupOomKills() {
#ifdef __linux__
    // CHUDWARE_CGROUP_ROOT names the cgroup directory itself, as for the resource governor.
    std::vector<std::string> dirs;
    if (const char* root = std::getenv("CHUDWARE_CGROUP_ROOT"); root && *root)
        dirs.emplace_back(root);
    std::string relative = "/";
    if (std::FILE* f = std::fopen("/proc/self/cgroup", "r")) {
        char line[4096];
        while (std::fgets(line, sizeof(line), f)) {
            if (std::strncmp(line, "0::", 3) != 0) continue;
            relative.assign(line + 3);
            while (!relative.empty() && (relative.back() == '\n' || relative.back() == '\r'))
                relative.pop_back();
            break;
        }
        std::fclose(f);
    }
    if (relative.empty() || relative.find("..") != std::string::npos) relative = "/";
    if (dirs.empty()) dirs = {"/sys/fs/cgroup" + relative, std::string("/sys/fs/cgroup")};
    for (const std::string& dir : dirs) {
        std::FILE* f = std::fopen((dir + "/memory.events").c_str(), "r");
        if (!f) continue;
        char key[64];
        long long value = 0;
        long long kills = -1;
        while (std::fscanf(f, "%63s %lld", key, &value) == 2)
            if (std::strcmp(key, "oom_kill") == 0) kills = value;
        std::fclose(f);
        if (kills >= 0) return kills;
    }
#endif
    return -1;
}

// A turn that failed while the kernel OOM-killed something in this cgroup (its OMP
// runtime, a solver, a sibling) reported only the symptom, e.g. "daemon connection
// closed". Say what happened; the worker's own reason is kept after it.
void noteOutOfMemory(nlohmann::json& result, long long kills) {
    if (kills <= 0 || !result.is_object()) return;
    log().line("worker_bridge: the system's OOM killer ran during an agent turn (%lld kill%s)",
               kills, kills == 1 ? "" : "s");
    const auto flag = [](const nlohmann::json& object, const char* key, bool value) {
        const auto it = object.find(key);
        return it != object.end() && it->is_boolean() && it->get<bool>() == value;
    };
    const auto turn = result.find("turn");
    const bool turnFailed = turn != result.end() && turn->is_object() &&
                            flag(*turn, "success", false) && !flag(*turn, "cancelled", true);
    if (!flag(result, "ok", false) && !turnFailed) return;
    const std::string text = "Part of the agent was stopped because the machine ran out of "
                             "memory (too many agents or solves at once). Send \"continue\" "
                             "to resume.";
    const auto annotate = [&](nlohmann::json& failed) {
        std::string reason = text;
        const auto it = failed.find("reason");
        if (it != failed.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
            reason += " (" + it->get<std::string>() + ")";
        failed["reason"] = reason;
        failed["out_of_memory"] = true;
    };
    annotate(result);
    if (turnFailed) annotate(*turn);
}
}  // namespace

void WorkerBridge::setDaemonIdentity(const std::string& hostdBin, const std::string& instanceKey) {
    daemonBin = hostdBin;
    daemonKey = instanceKey;
}

WorkerBridge::~WorkerBridge() {
    stop();
#ifdef _WIN32
    if (stdoutEvent_) CloseHandle(stdoutEvent_);
#endif
}

void WorkerBridge::clearActiveRun() {
    std::lock_guard<std::mutex> lk(controlMtx_);
    wipeString(activeWorkerRunId_);
    activeCtx_ = json::object();
}

void WorkerBridge::clearControlState() {
    std::lock_guard<std::mutex> lk(controlMtx_);
    wipeString(control_.token);
    wipeString(control_.endpoint);
    wipeString(control_.transport);
    wipeString(activeWorkerRunId_);
    activeCtx_ = json::object();
}

bool WorkerBridge::controlActiveRun(const std::string& action, const json& params,
                                    bool& matched, json& result, std::string& err,
                                    const json& ctx) {
    matched = false;
    err.clear();
    std::vector<WorkerBridge*> bridges;
    std::shared_ptr<ActorLanes> lanes;
    if (ctx.is_object() && ctx.value("cell", false)) {
        lanes = actorLanes(ctx, false, err);
        if (!lanes) return false;
    }
    auto& state = lanes ? lanes->state : pool();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (action == "cancel" && params.is_object()) {
            const auto run = params.find("run_id");
            if (run != params.end() && run->is_string()) {
                const auto found = state.pendingTurns.find(run->get_ref<const std::string&>());
                if (found != state.pendingTurns.end() && !found->second->started) {
                    const auto key = params.find("byok_key");
                    if (key != params.end()) {
                        for (const char* field : {"byok_key", "byok_provider", "byok_tenant"}) {
                            const auto supplied = params.find(field);
                            const auto original = found->second->params->find(field);
                            if ((supplied == params.end()) != (original == found->second->params->end()) ||
                                (supplied != params.end() && *supplied != *original)) {
                                matched = true;
                                err = "not_found";
                                return false;
                            }
                        }
                    }
                    if (!found->second->cancelled && ctx.is_object() &&
                        ctx.contains("control_delegate") && ctx["control_delegate"].is_object())
                        found->second->delegate = ctx["control_delegate"];
                    found->second->cancelled = true;
                    matched = true;
                    result = {{"ok", true}, {"run_id", *run}, {"cancelled", true}, {"active", false}};
                    if (found->second->delegate.is_object()) {
                        result["reason"] = "manager_stop";
                        result["stop_reason"] = "manager_stop";
                        result["control_delegate"] = found->second->delegate;
                    }
                    state.changed.notify_all();
                    return true;
                }
            }
        }
        if (lanes) bridges.push_back(lanes->primary);
        else if (agentCreated_.load(std::memory_order_acquire)) bridges.push_back(&agent());
        bridges.insert(bridges.end(), state.extras.begin(), state.extras.end());
    }
    for (auto* bridge : bridges) {
        if (bridge->controlActiveRunImpl(action, params, matched, result, err, ctx)) return true;
        if (matched) return false;
    }
    return false;
}

json WorkerBridge::applyCompactionPolicy(const json& params, const json& ctx) {
    std::string lookupError;
    std::shared_ptr<ActorLanes> lanes;
    if (ctx.is_object() && ctx.value("cell", false)) {
        lanes = actorLanes(ctx, false, lookupError);
        if (!lanes && !lookupError.empty())
            return {{"ok", false}, {"sessions", json::array()}, {"workers", json::array()},
                    {"reason", lookupError}};
        if (!lanes)
            return {{"ok", true}, {"sessions", json::array()}, {"workers", json::array()}};
    }
    auto& state = lanes ? lanes->state : pool();
    struct Target {
        WorkerBridge* bridge;
        std::string activeSession;
        std::vector<std::string> sessions;
    };
    std::vector<Target> targets;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.stopping)
            return {{"ok", false}, {"sessions", json::array()}, {"workers", json::array()},
                    {"reason", "worker bridge stopping"}};
        std::vector<WorkerBridge*> bridges;
        if (lanes) bridges.push_back(lanes->primary);
        else if (agentCreated_.load(std::memory_order_acquire)) bridges.push_back(&agent());
        bridges.insert(bridges.end(), state.extras.begin(), state.extras.end());
        for (auto* bridge : bridges) {
            const auto slot = state.slots.find(bridge);
            const bool reserved = slot != state.slots.end() &&
                                  (slot->second.reserved || slot->second.reaping);
            if (!reserved && bridge->livePid_.load(std::memory_order_acquire) <= 0) continue;
            Target target{bridge, slot != state.slots.end() && slot->second.reserved
                                     ? slot->second.sessionId : std::string(), {}};
            for (const auto& owner : state.owners)
                if (owner.second == bridge) target.sessions.push_back(owner.first);
            targets.push_back(std::move(target));
        }
    }
    std::vector<json> reports(targets.size());
    std::vector<std::thread> calls;
    calls.reserve(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
        calls.emplace_back([&, i] {
            auto* bridge = targets[i].bridge;
            ControlInfo info;
            {
                std::lock_guard<std::mutex> lock(bridge->controlMtx_);
                info = bridge->control_;
            }
            struct Wipe { ControlInfo& info; ~Wipe() { wipeString(info.token); } } wipe{info};
            json response;
            std::string err;
            if (info.token.empty()) err = "worker control endpoint unavailable";
            else if (!sendControlRequest(info.transport, info.endpoint, info.token,
                                         "apply_compaction_policy", params,
                                         response, err, ctx)) {}
            else if (!response.is_object() || !response.contains("ok") ||
                     !response["ok"].is_boolean())
                err = "worker returned invalid policy acknowledgement";
            else if (!response.contains("sessions") || !response["sessions"].is_array()) {
                if (!response["ok"].get<bool>() && response.value("reason", json()).is_string())
                    err = response["reason"].get<std::string>();
                if (err.empty())
                    err = "worker returned invalid policy acknowledgement";
            }
            if (!err.empty()) {
                json pending = json::array();
                for (const auto& session : targets[i].sessions)
                    pending.push_back({{"session_id", session}, {"ok", false},
                                       {"status", "pending"}, {"reason", err}});
                reports[i] = {{"ok", false}, {"status", "pending"}, {"reason", err},
                              {"sessions", std::move(pending)}};
            } else {
                // A reserved turn may not yet have registered its runtime when
                // this snapshot is taken. Do not acknowledge it as applied.
                if (!targets[i].activeSession.empty()) {
                    bool found = false;
                    for (const auto& session : response["sessions"])
                        if (session.is_object() &&
                            session.value("session_id", std::string()) == targets[i].activeSession)
                            found = true;
                    if (!found) {
                        response["ok"] = false;
                        response["sessions"].push_back({
                            {"session_id", targets[i].activeSession}, {"ok", false},
                            {"status", "pending"}, {"reason", "session not yet registered"}});
                    }
                }
                reports[i] = std::move(response);
            }
        });
    }
    for (auto& call : calls) call.join();
    json workers = json::array(), sessions = json::array();
    bool allApplied = true;
    for (size_t i = 0; i < reports.size(); ++i) {
        auto& report = reports[i];
        const bool valid = report.value("ok", false);
        allApplied = allApplied && valid;
        for (auto session : report["sessions"]) {
            if (!session.is_object() || !session.contains("ok") || !session["ok"].is_boolean() ||
                !session["ok"].get<bool>()) allApplied = false;
            if (session.is_object()) session["worker"] = i;
            sessions.push_back(std::move(session));
        }
        report["worker"] = i;
        workers.push_back(std::move(report));
    }
    return {{"ok", allApplied}, {"sessions", std::move(sessions)}, {"workers", std::move(workers)}};
}

bool WorkerBridge::releaseSession(const std::string& sessionId, std::string& err,
                                  const json& ctx) {
    err.clear();
    // No child: its OMP processes died with it, nothing is live to release.
    if (livePid_.load(std::memory_order_acquire) <= 0) return true;
    // Copied out: releasing can take seconds, and Stop for this worker's own running turn
    // must not wait behind it on controlMtx_.
    ControlInfo info;
    {
        std::lock_guard<std::mutex> lk(controlMtx_);
        info = control_;
    }
    struct Wipe {
        ControlInfo& info;
        ~Wipe() { wipeString(info.token); }
    } wipe{info};
    if (info.token.empty()) {
        err = "worker control endpoint unknown";
        return false;
    }
    json result;
    if (!sendControlRequest(info.transport, info.endpoint, info.token, "release",
                            json{{"session_id", sessionId}}, result, err, ctx, kReleaseTimeout))
        return false;
    if (result.value("ok", false)) return true;
    err = result.value("reason", std::string("release refused"));
    return false;
}

bool WorkerBridge::controlActiveRunImpl(const std::string& action, const json& params,
                                        bool& matched, json& result, std::string& err,
                                        const json& ctx) {
    matched = false;
    result = json::object();
    err.clear();
    if (!params.is_object()) return false;
    const auto runIt = params.find("run_id");
    if (runIt == params.end() || !runIt->is_string()) return false;
    const std::string runId = runIt->get<std::string>();
    if (runId.empty()) return false;

    // The endpoint belongs to the worker, not to one private connection. Copy it
    // under the state lock so a slow control request cannot delay another run's
    // control routing, a terminal response, or child teardown.
    ControlInfo info;
    {
        std::lock_guard<std::mutex> lk(controlMtx_);
        if (activeWorkerRunId_ != runId) return false;
        if (!identity_.empty() &&
            (!ctx.is_object() || ctx.value("workspace_key", std::string()) !=
                                     identity_.value("workspace_key", std::string()) ||
             ctx.value("actor_key", std::string()) != identity_.value("actor_key", std::string()) ||
             ctx.value("actor_hex", std::string()) != identity_.value("actor_hex", std::string()) ||
             ctx.value("epoch", int64_t{-1}) != identity_.value("epoch", int64_t{-1})))
            return false;
        matched = true;
        if (control_.token.empty()) {
            err = "worker control endpoint unavailable for active run";
            return false;
        }
        info = control_;
    }
    struct Wipe {
        ControlInfo& info;
        ~Wipe() { wipeString(info.token); }
    } wipe{info};
    // A refusal, timeout, or bad/closed response does not prove worker replacement.
    // Retain its credentials until reap()/stopChildLocked() clears them; stdio
    // cannot reacquire them while this run occupies the lane.
    return sendControlRequest(info.transport, info.endpoint, info.token,
                              action, params, result, err, ctx);
}

void WorkerBridge::stop() {
    stopping_.store(true, std::memory_order_release);
    std::unique_lock<std::timed_mutex> lk(mtx_, std::try_to_lock);
    if (!lk.owns_lock()) {
        // A call holds the lane — an agent turn holds it for hours. Waiting here wedged the
        // daemon on tray Quit / SIGTERM mid-turn (2026-09-24): the accept loop was gone, the
        // worker's engine socket hung, and the turn's next CAD call blocked forever. Ask the
        // active run to cancel, give it a bounded moment to return, then end the child so
        // the blocked readLine sees EOF and releases the lane.
        std::string runId;
        json ctx;
        {
            std::lock_guard<std::mutex> controlLock(controlMtx_);
            runId = activeWorkerRunId_;
            ctx = activeCtx_;
        }
        if (!runId.empty()) {
            bool matched = false;
            json ignored;
            std::string cancelErr;
            controlActiveRunImpl("cancel", json{{"run_id", runId}}, matched, ignored, cancelErr, ctx);
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!lk.try_lock() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!lk.owns_lock()) {
            terminateInFlightChild();
#ifndef _WIN32
            if (!identity_.empty()) {
                // A sandbox/provider ignoring TERM must not hold revocation forever.
                const auto killDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
                while (!lk.try_lock() && std::chrono::steady_clock::now() < killDeadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (!lk.owns_lock()) {
                    const pid_t pid = livePid_.load(std::memory_order_acquire);
                    if (pid > 0) { ::kill(-pid, SIGKILL); ::kill(pid, SIGKILL); }
                    lk.lock();
                }
            } else lk.lock();
#else
            lk.lock();  // Job termination unblocks both stdio directions.
#endif
        }
    }
    stopChildLocked();
}

void WorkerBridge::stopChildLocked() {
    clearControlState();
    {
        std::lock_guard<std::mutex> lock(workerIdentityMutex);
        livePid_.store(-1, std::memory_order_release);
    }
#ifdef _WIN32
    if (childStdinWr_) {
        // EOF runs worker_main's shutdown/finally without risking a blocking
        // shutdown write behind a poisoned or unresponsive stdio handler.
        CloseHandle(childStdinWr_);
        childStdinWr_ = nullptr;
    }
    if (process_) WaitForSingleObject(process_, 2000);
    reap();
#else
    if (!running_ && process_ < 0 && childStdinWr_ < 0 && childStdoutRd_ < 0) return;
    // Soft shutdown request, then reap (mirrors worker_client.cpp stop()).
    if (childStdinWr_ >= 0) {
        const std::string bye = identity_.empty()
            ? "{\"id\":0,\"method\":\"shutdown\"}\n"
            : json{{"id", 0}, {"method", "shutdown"}, {"params", json::object()},
                   {"ctx", identity_}}.dump() + "\n";
        ssize_t w = ::write(childStdinWr_, bye.data(), bye.size());
        (void)w;
        ::close(childStdinWr_);
        childStdinWr_ = -1;
    }
    if (process_ >= 0) {
        bool reaped = false;
        for (int i = 0; i < 200; ++i) {
            int status = 0;
            pid_t r = waitpid(process_, &status, WNOHANG);
            if (r == process_ || (r < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reaped) terminateWorkerProcess(process_);
        process_ = -1;
        livePid_.store(-1, std::memory_order_release);
    }
    if (childStdoutRd_ >= 0) {
        ::close(childStdoutRd_);
        childStdoutRd_ = -1;
    }
    chudware_ipc::clearLineBuffer(readBuf_);
    running_ = false;
#endif
}

void WorkerBridge::reap() {
    // Caller holds mtx_. Tear down without the graceful shutdown write (child
    // already dead or pipe broken).
    {
        // Invalidate before any wait/handle close can permit PID reuse.
        std::lock_guard<std::mutex> lock(workerIdentityMutex);
        livePid_.store(-1, std::memory_order_release);
    }
#ifdef _WIN32
    // Closing the noninherited job also kills straggling grandchildren after an
    // ordinary worker exit; no RPC process may survive its owning generation.
    {
        std::lock_guard<std::mutex> lock(nativeMtx_);
        if (childJob_) {
            TerminateJobObject(childJob_, 1);
            CloseHandle(childJob_);
            childJob_ = nullptr;
        }
        if (process_) {
            WaitForSingleObject(process_, 2000);
            CloseHandle(process_);
            process_ = nullptr;
        }
        livePid_.store(-1, std::memory_order_release);
    }
    if (childStdinWr_) { CloseHandle(childStdinWr_); childStdinWr_ = nullptr; }
    if (childStdoutRd_) { CloseHandle(childStdoutRd_); childStdoutRd_ = nullptr; }
#else
    if (childStdinWr_ >= 0) {
        ::close(childStdinWr_);
        childStdinWr_ = -1;
    }
    if (childStdoutRd_ >= 0) {
        ::close(childStdoutRd_);
        childStdoutRd_ = -1;
    }
    if (process_ >= 0) {
        int status = 0;
        pid_t r = reapCrashedWorker(process_, status);
        if (r == 0) {
            terminateWorkerProcess(process_);
        } else if (r < 0 && errno != ECHILD) {
            // best-effort
            ::kill(process_, SIGKILL);
            waitpid(process_, nullptr, 0);
        }
        process_ = -1;
        livePid_.store(-1, std::memory_order_release);
    }
#endif
    chudware_ipc::clearLineBuffer(readBuf_);
    running_ = false;
    clearControlState();
}

bool WorkerBridge::transportReady() const {
#ifdef _WIN32
    return process_ && childStdinWr_ && childStdoutRd_ && stdoutEvent_;
#else
    return process_ >= 0 && childStdinWr_ >= 0 && childStdoutRd_ >= 0;
#endif
}

bool WorkerBridge::childAlive() {
#ifdef _WIN32
    if (!process_) return false;
    if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) return true;
    DWORD code = 0;
    if (GetExitCodeProcess(process_, &code)) childExit_ = "exit code " + std::to_string(code);
    return false;
#else
    if (process_ < 0) return false;
    std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
    int status = 0;
    const pid_t reaped = reapCrashedWorker(process_, status);
    if (reaped == process_ || (reaped < 0 && errno == ECHILD)) {
        if (reaped == process_)
            childExit_ = WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status))
                                             : "exit code " + std::to_string(WEXITSTATUS(status));
        process_ = -1;
        livePid_.store(-1, std::memory_order_release);
        return false;
    }
    return true;
#endif
}

bool WorkerBridge::childGone() {
    if (!transportReady() || !childAlive()) return true;
#ifdef _WIN32
    return !PeekNamedPipe(childStdoutRd_, nullptr, 0, nullptr, nullptr, nullptr);
#else
    struct pollfd pfd{childStdoutRd_, POLLIN, 0};
    return ::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL));
#endif
}

namespace {
// A child that answered and lived this long has started properly; its loss is a first one again.
constexpr auto kWorkerSteady = std::chrono::seconds(30);
constexpr int kMaxRestartDelayS = 60;

// Between delayed restarts, a call that is not a plain read may start the worker this often.
constexpr auto kUserStartGap = std::chrono::seconds(5);

// Reads the GUI repeats by itself (ai_roles_get, omp_models_list, plm_item_list, ...), several a
// second between them. They never start a worker ahead of its delay. Anything else counts as
// something the user asked for; kUserStartGap bounds it, so a poll missing here cannot spin.
bool isBackgroundRead(const std::string& method) {
    static constexpr const char* words[] = {
        "get", "list", "status", "state", "info", "stats", "usage", "accounts", "poll",
        "activity", "baseline", "catalog", "preview", "warm", "snapshot", "presence", "overview",
        "history", "timeline", "changes", "caps", "thumbnail", "thumbnails",
    };
    for (std::size_t at = 0; at <= method.size();) {
        const std::size_t end = std::min(method.find('_', at), method.size());
        for (const char* word : words)
            if (method.compare(at, end - at, word) == 0) return true;
        at = end + 1;
    }
    return false;
}
}  // namespace

bool WorkerBridge::startAllowed(bool userAction, json& result, std::string& err) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= nextStart_) return true;
    if (userAction && now >= nextUserStart_) {
        nextUserStart_ = now + kUserStartGap;
        return true;
    }
    const auto next = userAction ? std::min(nextStart_, nextUserStart_) : nextStart_;
    const auto wait = std::chrono::duration_cast<std::chrono::seconds>(next - now).count() + 1;
    // The same text every time: the GUI drops repeats of a message by comparing it.
    err = "The background worker keeps stopping" +
          (childExit_.empty() ? std::string() : " (" + childExit_ + ")") +
          ". Chudware will keep trying to restart it.";
    result = json{{"code", "worker_restart_delayed"}, {"message", err}, {"retry_after_s", wait}};
    return false;
}

std::string WorkerBridge::noteChildLost(const std::string& reason) {
    // The pipe closes just before the process is gone; wait briefly for its exit code.
    for (int i = 0; i < 20 && childAlive(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto now = std::chrono::steady_clock::now();
    if (childAnswered_ && now - childStarted_ >= kWorkerSteady) quickLosses_ = 0;
    ++quickLosses_;
    const std::string& cause = childExit_.empty() ? reason : childExit_;
    // The first loss is replaced at once. From the second in a row: 1, 2, 4 ... 60 s.
    int delay = 0;
    if (quickLosses_ >= 2) delay = std::min(kMaxRestartDelayS, 1 << std::min(quickLosses_ - 2, 6));
    nextStart_ = now + std::chrono::seconds(delay);
    if (quickLosses_ > 2 && cause == loggedLoss_) return {};
    loggedLoss_ = cause;
    std::string loss = reason + (childExit_.empty() ? "" : ", " + childExit_);
    if (quickLosses_ >= 2) loss += "; it keeps stopping, so restarts are now delayed";
    return loss;
}

void WorkerBridge::noteChildSteady() {
    childAnswered_ = true;
    if (quickLosses_ == 0 || std::chrono::steady_clock::now() - childStarted_ < kWorkerSteady) return;
    if (quickLosses_ >= 2)
        log().line("worker_bridge: %s worker is up again after stopping %d times in a row",
                   laneName(), quickLosses_);
    quickLosses_ = 0;
    nextStart_ = {};
}

void WorkerBridge::terminateInFlightChild() {
#ifdef _WIN32
    std::lock_guard<std::mutex> lock(nativeMtx_);
    if (childJob_) TerminateJobObject(childJob_, 1);
#else
    const pid_t pid = static_cast<pid_t>(livePid_.load(std::memory_order_acquire));
    if (pid > 0) ::kill(pid, SIGTERM);
#endif
}

namespace {
bool allowWorkerSpawn(std::string& err) {
    const auto executable = chudware::platform::executablePath();
    const auto integrity = chudware::security::verifyInstalledPayload(
        executable, chudware::security::VerifyMode::ProtectedOperation);
    if (!integrity.ok) {
        err = "worker spawn blocked: protected_file_hash_mismatch";
        return false;
    }
    return true;
}

#ifdef _WIN32
// Native process plumbing follows WorkerClient and ChildSupervisor: UTF-16
// environment, explicit inherited handles, suspended launch, then job ownership.
struct WinHandle {
    HANDLE value = nullptr;
    ~WinHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    HANDLE release() { HANDLE result = value; value = nullptr; return result; }
};

std::string nativeError(const char* operation) {
    return std::string(operation) + " failed (" + std::to_string(GetLastError()) + ")";
}

bool overlappedWorkerOutput(WinHandle& parent, WinHandle& child, HANDLE event,
                            std::string& err) {
    auto& security = chudware_ipc::privateSecurity();
    if (!security.valid()) { err = "worker stdio private security unavailable"; return false; }
    // Private anonymous-name pipe: only the parent's end is overlapped. The
    // worker still receives an ordinary synchronous stdout handle.
    static std::atomic<std::uint64_t> sequence{0};
    const std::wstring name = L"\\\\.\\pipe\\chudware-worker-stdout-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
    parent.value = CreateNamedPipeW(name.c_str(),
        PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 0, 65536, 0, &security.attributes);
    if (parent.value == INVALID_HANDLE_VALUE) {
        err = nativeError("worker stdout pipe creation"); return false;
    }
    SECURITY_ATTRIBUTES inherited = security.attributes;
    inherited.bInheritHandle = TRUE;
    child.value = CreateFileW(name.c_str(), GENERIC_WRITE, 0, &inherited,
        OPEN_EXISTING, SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (child.value == INVALID_HANDLE_VALUE) {
        err = nativeError("worker stdout pipe connection"); return false;
    }
    OVERLAPPED connection{};
    connection.hEvent = event;
    if (!ConnectNamedPipe(parent.value, &connection)) {
        const DWORD error = GetLastError();
        if (error != ERROR_PIPE_CONNECTED) {
            if (error == ERROR_IO_PENDING) {
                // Never retire stack OVERLAPPED storage before cancellation completes.
                DWORD ignored = 0;
                CancelIoEx(parent.value, &connection);
                GetOverlappedResult(parent.value, &connection, &ignored, TRUE);
            }
            err = "worker stdout connection failed (" + std::to_string(error) + ")";
            return false;
        }
    }
    return true;
}

std::wstring workerEnvironment(const wchar_t* lane) {
    auto upper = [](std::wstring value) {
        for (auto& c : value) c = static_cast<wchar_t>(std::towupper(c));
        return value;
    };
    std::map<std::wstring, std::wstring> entries;
    wchar_t* parent = GetEnvironmentStringsW();
    if (!parent) return {};
    for (const wchar_t* p = parent; *p;) {
        const std::wstring entry(p);
        p += entry.size() + 1;
        const auto eq = entry.find(L'=', 1);  // preserve "=C:=..." drive entries
        if (eq != std::wstring::npos) entries[upper(entry.substr(0, eq))] = entry;
    }
    FreeEnvironmentStringsW(parent);
    entries[L"CHUDWARE_HOSTD_WORKER_LANE"] = std::wstring(L"CHUDWARE_HOSTD_WORKER_LANE=") + lane;
    // hostd workers always reach hostd, never an independent in-process engine.
    entries[L"CHUDWARE_ENGINE_DAEMON"] = L"CHUDWARE_ENGINE_DAEMON=1";
    if (!daemonKey.empty()) {
        entries[L"CHUDWARE_HOSTD_BIN"] =
            L"CHUDWARE_HOSTD_BIN=" + std::filesystem::u8path(daemonBin).wstring();
        entries[L"CHUDWARE_INSTANCE_KEY"] =
            L"CHUDWARE_INSTANCE_KEY=" + std::filesystem::u8path(daemonKey).wstring();
#ifndef CHUDWARE_DEVELOPER_BUILD
        entries.erase(L"CHUDWARE_HOSTD_PIPE");  // a production daemon never listens there
        entries.erase(L"CHUDWARE_HOSTD_SOCKET");
#endif
    }
    // Python's Windows default text encoding is the ANSI code page (cp1252), which cannot
    // decode the UTF-8 role cards, docs and tool output the services read and pipe. UTF-8
    // mode makes open(), subprocess text pipes and stdio UTF-8 for the worker and every
    // Python child it starts (the variable is inherited), matching Linux and macOS.
    entries[L"PYTHONUTF8"] = L"PYTHONUTF8=1";
    std::wstring block;
    for (const auto& entry : entries) { block += entry.second; block.push_back(L'\0'); }
    block.push_back(L'\0');
    return block;
}

std::string windowsPython() {
    // Same managed and portable interpreter layouts as bootstrap::runtimePython.
    const auto executableDir = std::filesystem::u8path(
        chudware::platform::executablePath()).parent_path();
    const auto appdata = envOr("APPDATA", "");
    for (const auto& root : {std::filesystem::u8path(appdata) / "Chudware", executableDir}) {
        if (root.empty() || (appdata.empty() && root == std::filesystem::path("Chudware"))) continue;
        const auto candidate = root / "runtime/venv/Scripts/python.exe";
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) return nativeUtf8(candidate.native());
    }
    // Developer-only PATH discovery; packaged workers never use an interpreter.
    return "python.exe";
}
#endif

#ifndef _WIN32
// Linux PR_SET_PDEATHSIG (guardParentDeath) fires when the THREAD that forked the child
// exits, not the process. hostd serves every connection on its own thread, so a worker
// forked while serving a short-lived connection was SIGKILLed the moment that client
// disconnected (2026-10-12: every agent worker died right after its turn's client
// closed, and the next turn paid a respawn and lost its live OMP sessions). All
// worker forks therefore run on one thread that lives as long as hostd (the same handoff
// ChildSupervisor::reaperLoop uses). The child body runs in the forked copy of this
// process, where the caller's stack is still mapped.
pid_t forkOnStableThread(const std::function<void()>& childBody, int& forkErrno) {
    struct Request {
        const std::function<void()>* body;
        pid_t pid = -1;
        int err = 0;
        bool done = false;
    };
    struct Spawner {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<Request*> queue;
    };
    // Leaked on purpose: the thread is never joined and must outlive static destruction.
    static Spawner* spawner = [] {
        auto* s = new Spawner();
        std::thread([s] {
            std::unique_lock<std::mutex> lock(s->mutex);
            for (;;) {
                s->changed.wait(lock, [s] { return !s->queue.empty(); });
                Request* request = s->queue.front();
                s->queue.erase(s->queue.begin());
                const pid_t pid = ::fork();
                if (pid == 0) {
                    (*request->body)();
                    _exit(127);
                }
                request->pid = pid;
                request->err = pid < 0 ? errno : 0;
                request->done = true;
                s->changed.notify_all();
            }
        }).detach();
        return s;
    }();
    Request request{&childBody};
    std::unique_lock<std::mutex> lock(spawner->mutex);
    spawner->queue.push_back(&request);
    spawner->changed.notify_all();
    spawner->changed.wait(lock, [&] { return request.done; });
    forkErrno = request.err;
    return request.pid;
}
#endif
}  // namespace
bool WorkerBridge::spawn(std::string& err) {
    // Caller holds mtx_. running_ must be false / fds closed.
    if (stopping_.load(std::memory_order_acquire)) {
        err = "worker bridge stopping";
        return false;
    }
    if (!allowWorkerSpawn(err)) return false;
    if (!pathsResolved_) {
        if (!identity_.empty()) {
            // Cell workers never honor developer interpreter/binary overrides.
            workerBin_ = adjacentWorkerBinary(err);
            if (workerBin_.empty()) return false;
            compiledWorker_ = true;
            repo_ = nativeUtf8(std::filesystem::u8path(workerBin_).parent_path().native());
        } else {
#ifdef CHUDWARE_DEVELOPER_BUILD
#ifndef _WIN32
        const std::string home = homeDir();
#endif
        if (const std::string env = envOr("CHUDWARE_WORKER_BIN", ""); !env.empty()) {
            std::error_code ec;
            workerBin_ = nativeUtf8(std::filesystem::weakly_canonical(std::filesystem::u8path(env), ec).native());
            if (ec) workerBin_ = env;
            compiledWorker_ = true;
        } else {
            workerBin_ = envOr("CHUDWARE_PYTHON", std::string());
            if (workerBin_.empty()) {
                #ifdef _WIN32
                workerBin_ = windowsPython();
                #else
                const std::string venv =
                    home.empty() ? std::string()
                                 : home + "/.local/share/Chudware/runtime/venv/bin/python";
                if (!venv.empty() && fileExists(venv)) {
                    workerBin_ = venv;
                } else {
                    for (const char* cand :
                         {"/usr/bin/python3", "/usr/local/bin/python3", "/usr/bin/python"}) {
                        if (fileExists(cand)) { workerBin_ = cand; break; }
                    }
                    if (workerBin_.empty()) workerBin_ = "python3";
                }
                #endif
            }
        }
        repo_ = compiledWorker_
                    ? nativeUtf8(std::filesystem::u8path(workerBin_).parent_path().native())
                    : developerRepoRoot();
#else
        workerBin_ = adjacentWorkerBinary(err);
        if (workerBin_.empty()) return false;
        if (const std::string env = envOr("CHUDWARE_WORKER_BIN", ""); !env.empty() &&
            !sameCanonicalPath(env, workerBin_)) {
            err = "CHUDWARE_WORKER_BIN must name the adjacent packaged worker";
            log().line("worker_bridge: spawn failed: %s", err.c_str());
            return false;
        }
        compiledWorker_ = true;
        repo_ = nativeUtf8(std::filesystem::u8path(workerBin_).parent_path().native());
#endif
        }
        pathsResolved_ = true;
    }

    if (workerBin_.empty()) {
        err = "CHUDWARE_WORKER_BIN is required in packaged builds";
        log().line("worker_bridge: spawn failed: %s", err.c_str());
        return false;
    }

    // Packaged binaries must resolve to a real manifest-owned file. Developer-mode bare
    // interpreter names may still defer to execlp's PATH search.
    if ((compiledWorker_ || workerBin_.find_first_of("/\\") != std::string::npos) &&
        !fileExists(workerBin_)) {
        err = (compiledWorker_ ? "Compiled worker not found at " : "Python runtime not found at ") +
              workerBin_;
        log().line("worker_bridge: spawn failed: %s", err.c_str());
        return false;
    }

    #ifdef _WIN32
    if (!identity_.empty()) { err = "cell workers are unsupported on Windows"; return false; }
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    WinHandle outRead, outWrite, inRead, inWrite, diagnostic, job, process, thread, readEvent;
    if (!stdoutEvent_) {
        readEvent.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!readEvent.value) { err = nativeError("worker stdout event creation"); return false; }
    }
    HANDLE event = stdoutEvent_ ? static_cast<HANDLE>(stdoutEvent_) : readEvent.value;
    if (!overlappedWorkerOutput(outRead, outWrite, event, err)) return false;
    if (!CreatePipe(&inRead.value, &inWrite.value, &security, 0) ||
        !SetHandleInformation(inWrite.value, HANDLE_FLAG_INHERIT, 0)) {
        err = nativeError("worker stdin setup"); return false;
    }
    // Do not change the inheritable flag of hostd's own console/log handle.
    const HANDLE stderrHandle = GetStdHandle(STD_ERROR_HANDLE);
    if (!stderrHandle || stderrHandle == INVALID_HANDLE_VALUE ||
        !DuplicateHandle(GetCurrentProcess(), stderrHandle, GetCurrentProcess(),
                         &diagnostic.value, 0, TRUE, DUPLICATE_SAME_ACCESS)) {
        diagnostic.value = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      &security, OPEN_EXISTING, 0, nullptr);
    }
    if (!diagnostic.value || diagnostic.value == INVALID_HANDLE_VALUE) {
        err = nativeError("worker stderr setup"); return false;
    }
    job.value = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job.value || !SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
                                              &limits, sizeof(limits))) {
        err = nativeError("worker job setup"); return false;
    }
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = inRead.value;
    startup.StartupInfo.hStdOutput = outWrite.value;
    startup.StartupInfo.hStdError = diagnostic.value;
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    std::vector<unsigned char> attributes(attributeSize);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attributeSize)) {
        err = nativeError("worker handle allowlist setup"); return false;
    }
    HANDLE inherited[] = {inRead.value, outWrite.value, diagnostic.value};
    const bool handlesReady = UpdateProcThreadAttribute(startup.lpAttributeList, 0,
        PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr) != FALSE;
    const auto launcher = std::filesystem::u8path(workerBin_).wstring();
    // A Windows filename cannot contain a quote; launcher is the only variable argv.
    std::wstring command = L"\"" + launcher + L"\"" +
        (compiledWorker_ ? L" --module worker" : L" -m services.worker_main");
    const auto directory = std::filesystem::u8path(repo_).wstring();
    const std::string laneAscii = laneName();
    const std::wstring laneWide(laneAscii.begin(), laneAscii.end());
    auto environment = workerEnvironment(laneWide.c_str());
    PROCESS_INFORMATION created{};
    // Under DETACHED_PROCESS every console tool the worker starts, and the base
    // interpreter a developer venv python.exe (CHUDWARE_PYTHON) re-spawns, opens a
    // visible terminal window. CREATE_NO_WINDOW gives the launched process a hidden
    // console for the whole tree to inherit. Its conhost is the launcher's child,
    // outside the worker's own descendant census.
    const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
                        EXTENDED_STARTUPINFO_PRESENT;
    const bool launched = handlesReady && !environment.empty() &&
        CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, flags, environment.data(),
                       directory.empty() ? nullptr : directory.c_str(), &startup.StartupInfo, &created);
    const DWORD launchError = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    if (!launched) {
        err = "worker launch failed (" + std::to_string(launchError) + ")"; return false;
    }
    process.value = created.hProcess;
    thread.value = created.hThread;
    if (!AssignProcessToJobObject(job.value, process.value) ||
        ResumeThread(thread.value) == static_cast<DWORD>(-1)) {
        err = nativeError("worker containment/activation");
        TerminateProcess(process.value, 1);  // Never run an uncontained child.
        WaitForSingleObject(process.value, 2000);
        return false;
    }
    {
        std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
        std::lock_guard<std::mutex> lock(nativeMtx_);
        process_ = process.release();
        childJob_ = job.release();
        livePid_.store(static_cast<long>(created.dwProcessId), std::memory_order_release);
        if (++nextWorkerGeneration == 0) ++nextWorkerGeneration;
        processGeneration_ = nextWorkerGeneration;
    }
    childStdoutRd_ = outRead.release();
    childStdinWr_ = inWrite.release();
    if (readEvent.value) stdoutEvent_ = readEvent.release();
    const long pid = static_cast<long>(created.dwProcessId);
    #else
    int outPipe[2] = {-1, -1}, inPipe[2] = {-1, -1};
    if (pipe(outPipe) != 0 || pipe(inPipe) != 0) {
        err = std::string("pipe() failed: ") + std::strerror(errno);
        for (int fd : outPipe) if (fd >= 0) ::close(fd);
        for (int fd : inPipe) if (fd >= 0) ::close(fd);
        return false;
    }

    constexpr const char* actorLauncher = "/opt/chudware/bin/chudware-actor-sandbox";
    std::vector<std::string> cellEnv;
    std::vector<char*> cellEnvp;
    std::vector<char*> cellArgv;
    std::string actorHex;
    if (!identity_.empty()) {
        if (!fileExists(actorLauncher)) {
            for (int fd : outPipe) ::close(fd);
            for (int fd : inPipe) ::close(fd);
            err = "actor sandbox launcher unavailable";
            return false;
        }
        actorHex = identity_["actor_hex"].get<std::string>();
        cellEnv = {
            "PATH=/opt/chudware/bin:/usr/bin:/bin", "LANG=C.UTF-8", "LC_ALL=C.UTF-8",
            "HOME=/actor/home", "XDG_DATA_HOME=/actor/data", "XDG_CONFIG_HOME=/actor/config",
            "XDG_RUNTIME_DIR=/actor/run", "CHUDWARE_OMP_BIN=/opt/chudware/bin/omp",
            "XDG_CACHE_HOME=/actor/cache", "TMPDIR=/tmp", "CHUDWARE_CELL=1",
            "CHUDWARE_HOSTD_SOCKET=/actor/run/hostd.sock",
            "CHUDWARE_NATIVE_ROOT=/work", "CHUDWARE_FS_ROOT=/work",
            "CHUDWARE_PROJECT_DIR=/work", "CHUDWARE_PROJECT_SAVE_DIR=/work",
            "CHUDWARE_WORKSPACE_KEY=" + identity_["workspace_key"].get<std::string>(),
            "CHUDWARE_ACTOR_KEY=" + identity_["actor_key"].get<std::string>(),
            "CHUDWARE_ACTOR_HEX=" + actorHex,
            std::string("CHUDWARE_HOSTD_WORKER_LANE=") + laneName()};
        for (auto& value : cellEnv) cellEnvp.push_back(value.data());
        cellEnvp.push_back(nullptr);
        cellArgv = {const_cast<char*>(actorLauncher), actorHex.data(),
                    const_cast<char*>("rw"), const_cast<char*>("--"), workerBin_.data(),
                    const_cast<char*>("--module"), const_cast<char*>("worker"), nullptr};
    }
    const pid_t parentPid = ::getpid();
    const std::function<void()> child = [&] {
        // Child: async-signal-safe orphan-proofing first (mirrors child_supervisor.cpp:310-315
        // in spirit).
        ::setpgid(0, 0);
        // Parent-death linkage: PDEATHSIG on Linux, a kqueue babysitter on
        // Darwin. Never returns if hostd already died.
        chudware::platform::guardParentDeath(parentPid);
        // stdin <- inPipe[0], stdout -> outPipe[1]; stderr stays (hostd log/console).
        dup2(inPipe[0], STDIN_FILENO);
        dup2(outPipe[1], STDOUT_FILENO);
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        // Close every other inherited fd (hostd's listen/client sockets etc.) so they never
        // leak into the worker child.
        chudware::platform::closeInheritedFds(3);
        if (!identity_.empty()) {
            // Everything was allocated before fork. No daemon credentials or loader
            // overrides survive. Only the trusted launcher may add egress settings.
#ifdef __linux__
            ::clearenv();
#endif
            ::execve(actorLauncher, cellArgv.data(), cellEnvp.data());
            _exit(127);  // Missing/failed sandbox is never an unsandboxed fallback.
        }
        if (!repo_.empty() && chdir(repo_.c_str()) != 0) {
            // Fall through; imports or resource lookup will fail clearly.
        }
        // This role belongs to the spawned child, not the hostd environment:
        // desktop/standalone workers continue to start with their full lifecycle.
        if (::setenv("CHUDWARE_HOSTD_WORKER_LANE", laneName(), 1) != 0)
            _exit(127);
        if (!daemonKey.empty()) {
            if (::setenv("CHUDWARE_HOSTD_BIN", daemonBin.c_str(), 1) != 0 ||
                ::setenv("CHUDWARE_INSTANCE_KEY", daemonKey.c_str(), 1) != 0)
                _exit(127);
#ifndef CHUDWARE_DEVELOPER_BUILD
            ::unsetenv("CHUDWARE_HOSTD_SOCKET");  // a production daemon never listens there
#endif
        }
        if (compiledWorker_)
            execlp(workerBin_.c_str(), workerBin_.c_str(), "--module", "worker", (char*)nullptr);
        else
            execlp(workerBin_.c_str(), workerBin_.c_str(), "-m", "services.worker_main",
                   (char*)nullptr);
        _exit(127);
    };
    int forkErrno = 0;
    const pid_t pid = forkOnStableThread(child, forkErrno);
    if (pid < 0) {
        err = std::string("fork failed: ") + std::strerror(forkErrno);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        return false;
    }

    // Parent mirrors the child's setpgid (whoever runs first wins; both same), then keeps our
    // ends and closes the child's.
    ::setpgid(pid, pid);
    ::close(inPipe[0]);
    ::close(outPipe[1]);
    fcntl(outPipe[0], F_SETFL, O_NONBLOCK);
    {
        std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
        process_ = pid;
        livePid_.store(pid, std::memory_order_release);
        if (++nextWorkerGeneration == 0) ++nextWorkerGeneration;
        processGeneration_ = nextWorkerGeneration;
    }
    childStdoutRd_ = outPipe[0];
    childStdinWr_ = inPipe[1];
    #endif
    chudware_ipc::clearLineBuffer(readBuf_);
    pendingActivityId_ = -1;
    discardingLine_ = false;
    running_ = true;
    childStarted_ = std::chrono::steady_clock::now();
    childAnswered_ = false;
    childExit_.clear();
    if (quickLosses_ < 2)
        log().line("worker_bridge: spawned %s services.worker_main pid=%d launcher=%s repo=%s",
                   laneName(), static_cast<int>(pid),
                   workerBin_.c_str(), repo_.c_str());
    return true;
}

bool WorkerBridge::writeLine(const std::string& line) {
    #ifdef _WIN32
    if (!childStdinWr_) return false;
    std::size_t sent = 0;
    while (sent < line.size()) {
        DWORD count = 0;
        const DWORD size = static_cast<DWORD>(std::min<std::size_t>(line.size() - sent, 65536));
        if (!WriteFile(childStdinWr_, line.data() + sent, size, &count, nullptr) || !count) return false;
        sent += count;
    }
    return true;
    #else
    if (childStdinWr_ < 0) return false;
    const char* p = line.data();
    size_t left = line.size();
    while (left > 0) {
        ssize_t n = ::write(childStdinWr_, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        left -= (size_t)n;
    }
    #endif
    return true;
}

bool WorkerBridge::readLine(std::string& line, int timeoutMs, bool* malformed, std::size_t maxBytes) {
    if (malformed) *malformed = false;
    auto start = std::chrono::steady_clock::now();
    size_t scanFrom = 0;
    #ifdef _WIN32
    bool workerExited = false;
    #endif
    for (;;) {
        size_t nl = readBuf_.find('\n', scanFrom);
        if (nl != std::string::npos) {
            chudware_ipc::takeLine(readBuf_, nl, line);
            if (discardingLine_ || nl > maxBytes) {
                discardingLine_ = false;
                chudware_ipc::clearLineBuffer(line);
                if (malformed) *malformed = true;
            }
            return true;  // Any bytes after the newline start the next reply.
        }
        if (discardingLine_ || readBuf_.size() > maxBytes) {
            chudware_ipc::clearLineBuffer(readBuf_);
            discardingLine_ = true;
        }
        scanFrom = readBuf_.size();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
        if (timeoutMs >= 0 && (int)elapsed > timeoutMs) return false;

        #ifdef _WIN32
        if (!childStdoutRd_ || !stdoutEvent_ || !process_) return false;
        if (!ResetEvent(stdoutEvent_)) return false;
        if (stdoutChunk_.empty()) stdoutChunk_.resize(65536);  // = the pipe's in-buffer
        char* chunk = stdoutChunk_.data();
        DWORD received = 0;
        OVERLAPPED operation{};
        operation.hEvent = stdoutEvent_;
        BOOL completed = ReadFile(childStdoutRd_, chunk, static_cast<DWORD>(stdoutChunk_.size()),
                                  &received, &operation);
        if (!completed && GetLastError() == ERROR_IO_PENDING) {
            const auto left = std::chrono::milliseconds(timeoutMs < 0 ? 0 : timeoutMs) -
                (std::chrono::steady_clock::now() - start);
            const auto milliseconds = std::chrono::ceil<std::chrono::milliseconds>(left).count();
            const DWORD waitMs = timeoutMs < 0 ? INFINITE :
                static_cast<DWORD>(std::clamp<std::int64_t>(milliseconds, 0, MAXDWORD - 1));
            HANDLE waits[] = {stdoutEvent_, process_};
            const DWORD wait = workerExited ? WaitForSingleObject(stdoutEvent_, waitMs)
                                           : WaitForMultipleObjects(2, waits, FALSE, waitMs);
            if (wait == WAIT_OBJECT_0) {
                completed = GetOverlappedResult(childStdoutRd_, &operation, &received, FALSE);
            } else {
                // Cancellation is only a request. Drain completion before the
                // OVERLAPPED or the lane's reusable event can retire.
                CancelIoEx(childStdoutRd_, &operation);
                completed = GetOverlappedResult(childStdoutRd_, &operation, &received, TRUE);
                if (completed && received) readBuf_.append(chunk, received);
                if (wait != WAIT_OBJECT_0 + 1) return false;
                // Root exit owns the whole tree's end. Closing every inherited
                // writer guarantees pending/future reads reach EOF after the
                // final buffered bytes; do not repeatedly wait on a signaled pid.
                terminateInFlightChild();
                workerExited = true;
                continue;
            }
        }
        if (!completed || !received) {
            CloseHandle(childStdoutRd_); childStdoutRd_ = nullptr; return false;
        }
        readBuf_.append(chunk, received);
        #else
        struct pollfd pfd;
        pfd.fd = childStdoutRd_;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = ::poll(&pfd, 1, 2);  // 2 ms tick — matches worker_client.cpp
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0) {
            bool dead = false;
            {
                std::lock_guard<std::mutex> identityLock(workerIdentityMutex);
                int status = 0;
                pid_t r = (process_ >= 0) ? reapCrashedWorker(process_, status) : -1;
                dead = r == process_ || (r < 0 && errno == ECHILD);
                if (dead) {
                    process_ = -1;
                    livePid_.store(-1, std::memory_order_release);
                }
            }
            if (dead) {
                char chunk[4096];
                ssize_t got = ::read(childStdoutRd_, chunk, sizeof(chunk));
                if (got > 0) {
                    readBuf_.append(chunk, (size_t)got);
                    continue;
                }
                return false;  // EOF / dead child, buffer drained
            }
            continue;
        }
        char chunk[4096];
        ssize_t got = ::read(childStdoutRd_, chunk, sizeof(chunk));
        if (got > 0) {
            readBuf_.append(chunk, (size_t)got);
        } else if (got == 0) {
            ::close(childStdoutRd_);
            childStdoutRd_ = -1;
            return false;  // EOF
        } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            ::close(childStdoutRd_);
            childStdoutRd_ = -1;
            return false;
        }
        #endif
    }
}

bool WorkerBridge::fetchControlInfo(std::string& err, const json& ctx) {
    {
        std::lock_guard<std::mutex> lk(controlMtx_);
        if (!control_.token.empty()) return true;
    }

    json info;
    std::string infoErr;
    // Usually the first request after a spawn, so it waits out the worker's start: a packaged
    // worker needs about 6 s, and minutes when it first has to unpack itself after an update.
    if (!callOnce("worker_control_info", json::object(), info, infoErr, 120000, {}, ctx)) {
        err = infoErr.empty() ? "worker control information unavailable" : infoErr;
        return false;
    }

    const auto wipeInfoToken = [&info] {
        if (!info.is_object()) return;
        const auto token = info.find("token");
        if (token != info.end() && token->is_string())
            wipeString(token->get_ref<std::string&>());
    };
    ControlInfo next;
    try {
        if (!info.is_object()) throw std::runtime_error("invalid");
        next.transport = info.at("transport").get<std::string>();
        next.endpoint = info.at("endpoint").get<std::string>();
        next.token = info.at("token").get<std::string>();
    } catch (...) {
        wipeInfoToken();
        wipeString(next.token);
        err = "worker control information is invalid";
        return false;
    }
    wipeInfoToken();
    if (!identity_.empty()) {
        // The worker sees only /actor; hostd sees that exact actor's cell-private state.
        // Refuse traversal and symlink escapes rather than accepting arbitrary endpoints.
        const std::filesystem::path endpoint(next.endpoint);
        bool safe = next.endpoint.compare(0, 7, "/actor/") == 0;
        for (const auto& part : endpoint)
            if (part == "." || part == "..") safe = false;
        const std::filesystem::path root =
            "/state/actors/" + identity_["actor_hex"].get<std::string>();
        if (safe) {
            const auto mapped = root / next.endpoint.substr(7);
            std::error_code ec;
            const auto resolved = std::filesystem::canonical(mapped, ec);
            const auto relative = resolved.lexically_relative(root);
            if (ec || relative.empty() || relative.is_absolute() ||
                *relative.begin() == "..") safe = false;
            else next.endpoint = resolved.string();
        }
        if (!safe) {
            wipeString(next.token);
            err = "worker control endpoint outside owning actor";
            return false;
        }
    }
    if (!validControlInfo(next.transport, next.endpoint, next.token)) {
        wipeString(next.token);
        wipeString(next.endpoint);
        wipeString(next.transport);
        err = "worker control information is invalid";
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(controlMtx_);
        wipeString(control_.token);
        control_ = std::move(next);
    }
    return true;
}

bool WorkerBridge::activityLocked(std::uint64_t& active, int timeoutMs) {
    active = 0;
    if (!running_) return true;
    if (stopping_.load(std::memory_order_acquire) || !transportReady()) return false;
    const bool pending = pendingActivityId_ >= 0;
    if (!pending) {
        pendingActivityId_ = nextId_++;
        json request = {{"id", pendingActivityId_}, {"method", "worker_activity"},
                        {"params", json::object()}};
        if (!identity_.empty()) request["ctx"] = identity_;
        if (!writeLine(request.dump() + "\n")) return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(pending ? 0 : std::max(0, timeoutMs));
    for (;;) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        std::string line;
        bool malformed = false;
        if (!readLine(line, static_cast<int>(std::max<std::int64_t>(0, remaining)),
                      &malformed, 64u * 1024u) || malformed) return false;
        const auto response = json::parse(line, nullptr, false);
        if (!response.is_object() || !response.contains("id") ||
            !response["id"].is_number_integer()) return false;
        if (response["id"] != pendingActivityId_) return false;
        if (response.contains("event") && !response.contains("ok")) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            continue;
        }
        pendingActivityId_ = -1;
        if (!response.contains("ok") || response["ok"] != true ||
            !response.contains("result") || !response["result"].is_object()) return false;
        const auto& value = response["result"];
        const auto count = [](const json& v, std::uint64_t& out) {
            if (!v.is_number_integer() || (!v.is_number_unsigned() && v.get<std::int64_t>() < 0))
                return false;
            const auto parsed = v.get<std::uint64_t>();
            if (parsed > static_cast<std::uint64_t>(INT64_MAX)) return false;
            out = parsed;
            return true;
        };
        if (!value.contains("active") || !count(value["active"], active) ||
            !value.contains("by_kind") || !value["by_kind"].is_object()) return false;
        std::uint64_t kinds = 0;
        for (const auto& [kind, number] : value["by_kind"].items()) {
            std::uint64_t ignored = 0;
            if (kind.empty() || kind.size() > 64 ||
                !std::all_of(kind.begin(), kind.end(), [](unsigned char c) {
                    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
                }) || !count(number, ignored)) return false;
            if (ignored > static_cast<std::uint64_t>(INT64_MAX) - kinds) return false;
            kinds += ignored;
        }
        if (kinds != active) { active = std::max(active, kinds); return false; }
        return value.contains("ok") && value["ok"] == true &&
               value.contains("complete") && value["complete"] == true;
    }
}

namespace {
// A packaged macOS worker is a Nuitka onefile program that unpacks itself into one per-build
// folder on its first start. Lanes starting together all unpack into that folder at once, and
// the losers exit ("failed to open ... for writing"): the Windows Store check's first start
// lost three or four workers that way, before Windows shipped the worker as a standalone
// folder. So until one worker of this process has answered, a lane's start waits for the one
// before it to answer a ping, which it can only do once unpacking is done. Linux and Windows
// run the worker from the bundled CPython runtime, which unpacks nothing, so their lanes
// start together.
#ifdef __APPLE__
constexpr bool kWorkerUnpacksOnFirstStart = true;
#else
constexpr bool kWorkerUnpacksOnFirstStart = false;
#endif
std::mutex firstWorkerMutex;
std::atomic<bool> firstWorkerAnswered{false};
}  // namespace

bool WorkerBridge::callOnce(const std::string& method, const json& params, json& result,
                            std::string& err, int timeoutMs, const EventFn& onEvent,
                            const json& ctx) {
    if (stopping_.load(std::memory_order_acquire)) {
        err = "worker bridge stopping";
        return false;
    }
    if (!running_) {
        std::unique_lock<std::mutex> first(firstWorkerMutex, std::defer_lock);
        if (kWorkerUnpacksOnFirstStart && identity_.empty() &&
            !firstWorkerAnswered.load(std::memory_order_acquire))
            first.lock();
        if (!spawn(err)) return false;
        if (first.owns_lock() && !firstWorkerAnswered.load(std::memory_order_acquire)) {
            json pong;
            // Unpacking takes minutes on a slow disk, as in fetchControlInfo. Any reply proves
            // the worker is unpacked and serving: one without "ping" answers ok:false, which
            // leaves `pong` set, while a dead or silent worker leaves it null.
            if (!callOnce("ping", json::object(), pong, err, 300000, {}, ctx) && pong.is_null())
                return false;
            err.clear();
            firstWorkerAnswered.store(true, std::memory_order_release);
        }
    }

    const int id = nextId_++;
    if (!writeLine(chudware_ipc::encodeRequest(id, method, params, identity_.empty() ? nullptr : &ctx)
                   + "\n")) {
        err = "write failed";
        return false;
    }

    for (;;) {
        std::string resp;
        bool malformed = false;
        if (!readLine(resp, timeoutMs, &malformed)) {
            // Distinguish child death (EOF / reaped) from a live slow call so
            // the outer retry only respawns on a dead child.
            err = (!transportReady() || !childAlive()) ? "closed waiting for response"
                                                      : "timeout waiting for response";
            return false;
        }
        if (malformed) {
            if (pendingActivityId_ >= 0) { pendingActivityId_ = -1; continue; }
            err = "worker response frame exceeds 64 MiB";
            return false;
        }
        if (resp.empty()) continue;
        json j;
        try {
            j = json::parse(resp);
        } catch (...) {
            continue;  // ignore non-JSON noise
        }
        if (!j.contains("id") || j["id"].is_null()) continue;
        // id may be number; tolerate int-or-int64
        int rid = -1;
        try {
            rid = j["id"].get<int>();
        } catch (...) {
            continue;
        }
        if (rid != id) {
            if (rid == pendingActivityId_ && j.contains("ok")) pendingActivityId_ = -1;
            continue;
        }

        // Matching streamed progress is delivered once, before the terminal response.
        if (j.contains("event") && j.contains("data") && !j.contains("ok")) {
            if (onEvent) {
                try {
                    onEvent(j["data"]);
                } catch (...) {
                    // Event delivery is transparency only; it must not poison the
                    // worker transport or turn an eventual success into failure.
                }
            }
            continue;
        }

        // A later terminal response proves the earlier serialized census ended,
        // even if that census's response was malformed. Never consume this reply
        // for the timed-out probe or replace a live lane because of its deadline.
        pendingActivityId_ = -1;
        noteChildSteady();
        if (j.value("ok", false)) {
            result = j.contains("result") ? std::move(j["result"]) : json::object();
            return true;
        }
        // ok:false — structured envelope preferred (protocol-2).
        {
            const auto it = j.find("error");
            if (it != j.end() && it->is_object()) {
                err = it->value("message", std::string("rpc error"));
                result = std::move(*it);
                return false;
            }
            err = (it != j.end() && it->is_string()) ? it->get<std::string>()
                                                     : std::string("unknown rpc error");
            result = json::object();
            return false;
        }
    }
}

bool WorkerBridge::call(const std::string& method, const json& params, json& result,
                        std::string& err, int timeoutMs, const EventFn& onEvent,
                        const json& ctx, const std::function<bool()>& admitTurn) {
#ifdef _WIN32
    if (!identity_.empty() || (ctx.is_object() && ctx.value("cell", false))) {
        err = "cell workers are unsupported on Windows";
        result = json{{"code", "cell_refused"}, {"message", err}};
        return false;
    }
#endif
    // Only this lane's stdio mutex is held; an agent turn cannot serialize
    // clients using the independent general-worker channel. WITHIN a lane the wait for
    // the stdio channel is bounded: an agent_admin_turn holds its worker for hours,
    // and a plain lock parked every other agent-lane call (subscription_accounts from the
    // Copilot usage rings) behind it past its 120 s bound until the long-tier watchdog
    // _Exit'ed hostd with the live session's docs (2026-09-27). A non-turn call behind a
    // running turn fails at once — the GUI's single async RPC lane must not sit out its
    // whole timeout per poll — and any other wait ends at the call's own timeout.
    // timeoutMs < 0 (an agent_admin_turn without a caller budget) has no deadline: the
    // turn ends on its reply, Stop over the control lane, child death or stop().
    const bool longAgentTurn = method == "agent_admin_turn";
    if (timeoutMs == 0)
        timeoutMs = !identity_.empty() && longAgentTurn ? -1 : 120000;
    const bool unbounded = timeoutMs < 0;
    const auto laneDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(unbounded ? 0 : timeoutMs);
    std::unique_lock<std::timed_mutex> lk(mtx_, std::defer_lock);
    while (!lk.try_lock_for(std::chrono::milliseconds(50))) {
        bool turnActive = false;
        {
            std::lock_guard<std::mutex> controlLock(controlMtx_);
            turnActive = !activeWorkerRunId_.empty();
        }
        // An interactive sign-in (omp_login) occupies the service worker until the user
        // finishes the browser step. Like a turn, it is a hold of unknown length: refuse at
        // once rather than let every provider poll queue for its whole timeout behind it.
        const bool signInActive = exclusiveCall_.load(std::memory_order_acquire);
        if (stopping_.load(std::memory_order_acquire)) {
            err = "worker bridge stopping";
            return false;
        }
        if (((turnActive || signInActive) && !longAgentTurn) ||
            (!unbounded && std::chrono::steady_clock::now() >= laneDeadline)) {
            err = turnActive ? "worker lane busy (agent turn in progress)"
                  : signInActive ? "worker lane busy (sign-in in progress)"
                                 : "worker lane busy";
            result = json{{"code", "worker_lane_busy"}, {"message", err}};
            return false;
        }
    }
    result = json::object();
    err.clear();
    if (stopping_.load(std::memory_order_acquire)) {
        err = "worker bridge stopping";
        return false;
    }
    struct ExclusiveCall {
        std::atomic<bool>& flag;
        bool held;
        ~ExclusiveCall() { if (held) flag.store(false, std::memory_order_release); }
    } exclusiveCall{exclusiveCall_, serviceLane_ && method == "omp_login"};
    if (exclusiveCall.held) exclusiveCall_.store(true, std::memory_order_release);

    std::string runId;
    if (longAgentTurn && params.is_object()) {
        const auto runIt = params.find("run_id");
        if (runIt != params.end() && runIt->is_string()) runId = runIt->get<std::string>();
    }
    if (longAgentTurn && runId.empty()) {
        err = "agent_admin_turn requires a non-empty run_id";
        return false;
    }

    // Child died (write fail/EOF) → reap + respawn once, then fail. A child that keeps dying is
    // respawned after a growing delay instead (startAllowed).
    // Timeouts and method-level errors do NOT respawn, and neither does an agent turn
    // the worker had already received: a turn is not idempotent. Replaying it on the
    // fresh worker started the same prompt as a SECOND run in a new OMP session
    // with no GUI attached (2026-09-27, c221: the app went away mid-turn, the replay
    // ran 23 min unwatched, edited the user's firmware repo and pushed it; the GUI
    // later listed it as an "external" conversation, c223). The conversation resumes
    // from its persisted session when the user sends "continue".
    // While a failing worker's restarts are delayed, a user action may still start it, once.
    bool userStart = !isBackgroundRead(method);
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string attemptErr;
        result = json::object();
        // Nothing of this call has been sent yet, so a worker that ended since the last one is
        // replaced here even for an agent turn. Once it is sent, a turn is never sent again.
        if (running_ && childGone()) {
            if (const std::string loss = noteChildLost("ended while idle"); !loss.empty())
                log().line("worker_bridge: %s child lost before %s (%s)", laneName(),
                           method.c_str(), loss.c_str());
            reap();
        }
        if (!running_) {
            if (!startAllowed(userStart, result, err)) return false;
            userStart = false;
        }

        // The authenticated side channel must be known before an online turn
        // starts. Otherwise stdio would be occupied by an uncancellable call.
        if (longAgentTurn && !fetchControlInfo(attemptErr, ctx)) {
            const bool childDead =
                attemptErr == "write failed" || attemptErr == "closed waiting for response";
            if (!childDead) {
                err = std::move(attemptErr);
                return false;
            }
            if (const std::string loss = noteChildLost(attemptErr); !loss.empty())
                log().line("worker_bridge: %s child lost before %s (%s)", laneName(),
                           method.c_str(), loss.c_str());
            reap();
            err = std::move(attemptErr);
            if (attempt == 1 || stopping_.load(std::memory_order_acquire)) return false;
            continue;
        }

        if (longAgentTurn) {
            std::lock_guard<std::mutex> controlLock(controlMtx_);
            activeWorkerRunId_ = runId;
            activeCtx_ = ctx;
        }
        if (longAgentTurn && admitTurn && !admitTurn()) {
            clearActiveRun();
            return true;
        }
        const long long oomKillsBefore = longAgentTurn ? cgroupOomKills() : -1;
        const bool ok =
            callOnce(method, params, result, attemptErr, timeoutMs, onEvent, ctx);
        clearActiveRun();
        const bool childDead =
            attemptErr == "write failed" || attemptErr == "closed waiting for response";
        const bool methodError = result.is_object() && result.contains("code");
        if (ok) {
            if (oomKillsBefore >= 0) noteOutOfMemory(result, cgroupOomKills() - oomKillsBefore);
            return true;
        }

        if (methodError || !childDead) {
            err = std::move(attemptErr);
            return false;
        }
        // A partial write may already have delivered the prompt. Never replay a turn.
        const bool replayable = !longAgentTurn;
        const std::string loss = noteChildLost(attemptErr);
        if (!replayable || !loss.empty())
            log().line("worker_bridge: %s child lost during %s (%s)%s", laneName(), method.c_str(),
                       loss.empty() ? attemptErr.c_str() : loss.c_str(),
                       replayable ? "" : "; turn not replayed");
        reap();
        if (!replayable) {
            const long long oomKillsAfter = oomKillsBefore >= 0 ? cgroupOomKills() : -1;
            const bool outOfMemory = oomKillsAfter > oomKillsBefore;
            if (outOfMemory)
                log().line("worker_bridge: the system's OOM killer ran during %s (%lld kill%s)",
                           method.c_str(), oomKillsAfter - oomKillsBefore,
                           oomKillsAfter - oomKillsBefore == 1 ? "" : "s");
            err = outOfMemory ? "worker killed for memory during agent turn"
                              : "worker lost during agent turn";
            result = json{{"code", outOfMemory ? "worker_out_of_memory" : "worker_lost_mid_turn"},
                          {"message",
                           outOfMemory
                               ? "The agent's worker was stopped because the machine ran out "
                                 "of memory (too many agents or solves at once, or a mesh or "
                                 "solve too large for this machine). The turn was not "
                                 "restarted. Send \"continue\" to resume the conversation; "
                                 "run fewer agents at once or use a coarser mesh (a larger "
                                 "element size)."
                               : "The agent worker stopped mid-turn; the turn was not "
                                 "restarted. Send \"continue\" to resume the conversation."}};
            return false;
        }
        err = std::move(attemptErr);
        if (attempt == 1 || stopping_.load(std::memory_order_acquire)) return false;
        // loop: respawn inside fetchControlInfo/callOnce, unless restarts are now delayed
    }
    return false;
}

}  // namespace hostd

