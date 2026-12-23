// Lazily-spawned, independent services-worker stdio lanes for hostd.
// Each lane owns a child, stdio channel, and mutex. A long OMP turn
// cannot serialize unrelated PLM/manufacturing/parts requests.
// Desktop GUI keeps its own WorkerClient; these lanes serve hostd only.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include <sys/types.h>
#endif

namespace hostd {

class WorkerBridge {
public:
    static WorkerBridge& agent();
    // Non-turn, session-free service calls (provider/catalog/auth, model assignments,
    // subscription accounts, skills): a worker that never runs a turn, so they are served
    // while the agent lane is held by one.
    static WorkerBridge& service();
    static WorkerBridge& general();
    // Explicitly classify worker methods. Unknown methods use the general lane.
    static WorkerBridge& forMethod(const std::string& method);
    // Called synchronously for each matching streamed worker notification's
    // "data" payload while call() waits for the terminal response.
    using EventFn = std::function<void(const nlohmann::json&)>;

    // Route turns to independent agent workers, keeping each conversation single-flight.
    static bool dispatch(const std::string& method, const nlohmann::json& params,
                         nlohmann::json& result, std::string& err, int timeoutMs,
                         const EventFn& onEvent,
                         const nlohmann::json& ctx = nlohmann::json::object());

    // Send {method, params} to the services worker; block until the matching
    // response (default 120 s — plm_overview on a large project is 10–30 s; 0 means that
    // default). timeoutMs bounds the silence between response lines; < 0 waits without a
    // deadline (an agent turn with no caller budget) until the reply, child death or stop().
    //
    // Returns true on ok:true (result filled). Returns false on transport
    // failure or ok:false; err is always set on false, and result may hold a
    // structured {code,message,...} error envelope when the worker supplied one.
    bool call(const std::string& method, const nlohmann::json& params,
              nlohmann::json& result, std::string& err, int timeoutMs = 120000,
              const EventFn& onEvent = {},
              const nlohmann::json& ctx = nlohmann::json::object(),
              const std::function<bool()>& admitTurn = {});

    // Attempt cancel/steer through the authenticated worker side channel only
    // when a previously-created bridge has the exact requested run active.
    // Returns true only when control succeeded and result is filled. matched
    // distinguishes an active-run transport failure from an inactive request,
    // which the caller must leave on the ordinary core control path. This never
    // constructs or starts the worker.
    static bool controlActiveRun(const std::string& action,
                                 const nlohmann::json& params, bool& matched,
                                 nlohmann::json& result, std::string& err,
                                 const nlohmann::json& ctx = nlohmann::json::object());

    // Apply saved policy to already-created agent workers over their independent
    // authenticated control endpoints. Never starts or restarts a worker.
    static nlohmann::json applyCompactionPolicy(
        const nlohmann::json& params,
        const nlohmann::json& ctx = nlohmann::json::object());

    // Retire only this actor/workspace's generations at or below the cutoff.
    // Newer generations must survive delayed or repeated authority updates.
    static void revokeActor(const std::string& actorKey,
                            const std::string& workspaceKey,
                            std::int64_t revokedThrough);

    // Shutdown of the child (idempotent). Called from ~WorkerBridge and daemon exit. Never
    // waits behind an in-flight call: a live agent turn is cancelled through the control lane,
    // then the child is terminated if it has not returned within a short grace.
    void stop();

    // Name this daemon to the workers it starts. Their Python clients otherwise derive its
    // address from inherited variables that a production daemon ignores, and miss it. Call
    // before the first worker starts.
    static void setDaemonIdentity(const std::string& hostdBin, const std::string& instanceKey);

    // Stop every lazily-created child without constructing an unused lane.
    static void shutdownIfCreated();

    // Stop extra agent-turn workers idle past the pool's limit, in every pool. Turn
    // selection already does this; the daemon also calls it on a timer, so an idle
    // worker's memory is returned without waiting for the next turn.
    static void reapIdleWorkers();

    struct Activity {
        std::uint64_t busy = 0, background = 0, unknown = 0;
    };
    // Snapshot already-created lanes only. Busy/reserved lanes never wait.
    static Activity activity();

    // Frozen at the start of a desktop stale-binary drain. A PID alone can be
    // recycled; generation identifies the particular child owned by this daemon.
    struct AgentPeer {
        long pid;
        std::uint64_t generation;
        std::string sessionId;
        std::uint64_t reservation;
    };
    static std::vector<AgentPeer> snapshotAgentPeers();
    static bool ownsAgentPeer(const std::vector<AgentPeer>& snapshot, long peerPid);

private:
    explicit WorkerBridge(bool agentLane, bool turnWorker = false,
                          nlohmann::json identity = nlohmann::json::object(),
                          bool serviceLane = false)
        : identity_(std::move(identity)), agentLane_(agentLane), turnWorker_(turnWorker),
          serviceLane_(serviceLane) {}
    ~WorkerBridge();
    WorkerBridge(const WorkerBridge&) = delete;
    WorkerBridge& operator=(const WorkerBridge&) = delete;


    struct AgentPool;
    static AgentPool& pool();
    struct ActorLanes;
    struct ActorRegistry;
    static ActorRegistry& actorRegistry();
    static std::shared_ptr<ActorLanes> actorLanes(const nlohmann::json& ctx,
                                                bool create, std::string& err);
    static bool isAgentMethod(const std::string& method);
    // The session-free service calls the dedicated service worker answers (see service()).
    // Exact names and prefixes, reviewed against worker_rpc.py: each is served from disk-
    // backed stores or the shared OMP auth service, never from a turn's in-memory session.
    static bool isServiceMethod(const std::string& method);
    // CHUDWARE_HOSTD_WORKER_LANE value for this worker.
    const char* laneName() const {
        return turnWorker_ ? "agent-turn" : agentLane_ ? "agent" : serviceLane_ ? "service" : "general";
    }
    static void stopActorLanes(const std::shared_ptr<ActorLanes>& lanes);
    static void reapIdleExtras(AgentPool& state);
    static void releaseTurn(AgentPool& state, WorkerBridge* bridge);
    // Ask this worker to dispose its idle live runtime for one conversation (control
    // action "release") so another worker can resume it from its session file.
    bool releaseSession(const std::string& sessionId, std::string& err,
                        const nlohmann::json& ctx);
    bool spawn(std::string& err);
    void reap();  // close fds, waitpid; leaves running_=false
    bool childAlive();  // caller holds mtx_; does not discard buffered stdout
    bool childGone();  // caller holds mtx_, no call pending: ended, or its stdout is closed; never waits
    // Restart back-off; the caller holds mtx_. A lane whose child keeps ending soon after its
    // start is restarted after a growing delay, not on every call (see startAllowed).
    bool startAllowed(bool userAction, nlohmann::json& result, std::string& err);
    // Returns the text for the log when this loss is a change worth a line, else "".
    std::string noteChildLost(const std::string& reason);
    void noteChildSteady();
    bool transportReady() const;
    void terminateInFlightChild();  // safe without mtx_
    void stopChildLocked();  // graceful child shutdown; caller holds mtx_
    bool writeLine(const std::string& line);
    bool readLine(std::string& line, int timeoutMs, bool* malformed = nullptr,
                  std::size_t maxBytes = 64u * 1024u * 1024u);  // <0: no deadline
    bool activityLocked(std::uint64_t& active, int timeoutMs);  // never spawns/stops
    // One attempt: ensure child, write request, read id-matched response.
    // On write-fail/EOF sets err and returns false (caller may reap+retry).
    bool callOnce(const std::string& method, const nlohmann::json& params,
                  nlohmann::json& result, std::string& err, int timeoutMs,
                  const EventFn& onEvent, const nlohmann::json& ctx);
    bool fetchControlInfo(std::string& err, const nlohmann::json& ctx);
    bool controlActiveRunImpl(const std::string& action,
                              const nlohmann::json& params, bool& matched,
                              nlohmann::json& result, std::string& err,
                              const nlohmann::json& ctx);
    void clearControlState();
    void clearActiveRun();

#ifdef _WIN32
    void* childStdinWr_ = nullptr;   // HANDLE, write -> child stdin
    void* childStdoutRd_ = nullptr;  // HANDLE, read <- child stdout
    void* stdoutEvent_ = nullptr;   // one reusable OVERLAPPED completion event per lane
    void* process_ = nullptr;       // HANDLE
    void* childJob_ = nullptr;      // kill-on-close ownership of the entire worker tree
    // Protect handle teardown against stop() terminating an in-flight generation.
    std::mutex nativeMtx_;
    // One overlapped ReadFile target sized to the stdout pipe's 64 KiB buffer, so a
    // large reply drains in a few reads instead of one per 4 KiB. A member, not a
    // stack array: a cancelled read may still complete into it.
    std::vector<char> stdoutChunk_;
#else
    int childStdinWr_ = -1;   // write -> child stdin
    int childStdoutRd_ = -1;  // read  <- child stdout
    pid_t process_ = -1;
#endif
    // Generation presence without the stdio lock: release must stay off busy stdio.
    std::atomic<long> livePid_{-1};
    // Guarded by workerIdentityMutex in worker_bridge.cpp, including every reap.
    std::uint64_t processGeneration_ = 0;
    std::string readBuf_;
    int nextId_ = 1;
    bool running_ = false;
    // Guarded by mtx_, like running_.
    int quickLosses_ = 0;       // children in a row that ended before staying up
    bool childAnswered_ = false;
    std::string childExit_;     // how the last child ended, "" while unknown
    std::string loggedLoss_;    // what ended the child in the last log line
    std::chrono::steady_clock::time_point childStarted_{};
    std::chrono::steady_clock::time_point nextStart_{};      // for background reads
    std::chrono::steady_clock::time_point nextUserStart_{};  // for every other call
    int pendingActivityId_ = -1;  // retained across bounded probe timeouts
    bool discardingLine_ = false;
    // Resolved once on first spawn. Packaged builds use only the canonical adjacent worker;
    // developer builds retain CHUDWARE_WORKER_BIN / CHUDWARE_PYTHON source execution.
    std::string workerBin_;
    std::string repo_;
    bool compiledWorker_ = false;
    bool pathsResolved_ = false;
    struct ControlInfo {
        std::string transport;
        std::string endpoint;
        std::string token;
    };
    std::mutex controlMtx_;
    ControlInfo control_;
    std::string activeWorkerRunId_;
    nlohmann::json activeCtx_ = nlohmann::json::object();

    const nlohmann::json identity_;

    const bool agentLane_;
    const bool turnWorker_;
    const bool serviceLane_;
    // A long interactive call (omp_login) holds this lane's stdio until the user finishes the
    // browser step. Every other call on the lane then fails fast with worker_lane_busy, like a
    // call behind an agent turn, instead of queueing for its whole timeout.
    std::atomic<bool> exclusiveCall_{false};
    // Timed: a call waits for the lane no longer than its own timeout (see call()). A plain
    // lock let an agent-lane call queue behind an hours-long agent_admin_turn until hostd's
    // long-tier watchdog killed the whole daemon (2026-09-27, subscription_accounts).
    std::timed_mutex mtx_;
    // Set once stop() begins: an in-flight call that loses its child must not respawn one.
    std::atomic<bool> stopping_{false};
    static std::atomic<bool> agentCreated_;
    static std::atomic<bool> generalCreated_;
    static std::atomic<bool> serviceCreated_;
};

}  // namespace hostd
