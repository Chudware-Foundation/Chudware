// Document-free GUI background queries, shared by EngineClient (which gives them a private
// per-thread hostd connection) and AsyncRpc (which runs them on their own dispatch lane), so a
// slow provider/worker status call never queues a document call behind it.
#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace chudware_ipc {

// Which hostd worker answers a background query: WorkerBridge::forMethod routes each
// method to its general, service or agent worker, and a worker serves one call at a time.
// AsyncRpc keeps one FIFO per value, so a slow call on one worker (the first model list
// starts the agent runtime and can take tens of seconds) never holds back a query that
// another worker would have answered at once. A name filed under the wrong worker only
// waits longer than it had to.
// Control is a message or stop for a running turn. WorkerClient already sends it over its own
// short-lived connection and no worker queue holds it, so it needs only a FIFO of its own.
enum class BackgroundLane { None, General, Service, Agent, Control };
inline constexpr int kBackgroundLanes = 4;

// By name alone. Server::clientLoop dispatches synchronously: sharing one socket would
// still queue the GUI behind cold worker/provider calls even without a client mutex.
// These exact names are document-free catalogs/status (worker_rpc.py's
// subscription, OMP, skills and prompt handlers; fw_projects/status and
// engine capability queries). Do NOT generalize to prefixes: unknown methods,
// mints, document reads/edits and all registry/hold/subscription RPCs retain the
// primary client identity, including its ro/CAS and edit-hold semantics.
// omp_login is the one long call here (a whole browser OAuth flow, minutes): on the
// primary socket it would park every other primary-socket call for that long.
// The PLM reads list a project folder's branches/items/status (git on a cold worker
// took 39 s and held a doc_open behind it); they take a path, never a document. The git_*
// reads behind the same panel (status, log, branches, remotes, tree, file and diff views, and
// the gh repo/PR/issue/auth lookups, which go over the network) are the same kind of call.
// Git writes (stage, commit, push, pull, fetch, checkout, init, login) stay on the primary
// client.
// The subagent_* methods work on a project folder's on-disk registry (WorkerBridge::isAgentMethod
// says why that is safe on the general worker). Behind a rebuild a message to a sub-agent sat on
// "Sending...", and the roster poll in turn held document calls while that worker was busy. All
// five stay together so a message, a stop and the reads that show them keep their order.
// ai_roles_get reads the role assignments from config.json; the composer polls it every
// 2 s and the first call cold-starts hostd's service worker (held a bootstrap ~1.4 s).
inline BackgroundLane backgroundLane(const std::string& method) {
    static constexpr const char* general[] = {
        "ping", "daemon_status", "fw_projects", "fw_status", "em_status", "sim_caps",
        "topology_capabilities", "topology_dfam",
        "plm_branch_list", "plm_item_list", "plm_status",
        "git_status", "git_log", "git_branches", "git_remotes", "git_tree", "git_show",
        "git_diff", "git_is_repo", "git_repo_info", "git_pr_list", "git_issue_list",
        "git_gh_auth_status",
        "subagent_list", "subagent_transcript", "subagent_steer", "subagent_control",
        "subagent_terminate"
    };
    static constexpr const char* service[] = {
        "subscription_accounts", "subscription_status", "subscription_usage",
        "omp_provider_list", "omp_auth_state", "omp_logout_accounts", "omp_models_list",
        "omp_login", "omp_test_connection", "omp_runtime_status", "omp_config_get",
        "skills_list", "skills_get", "ai_roles_get"
    };
    static constexpr const char* agent[] = {
        "worker_control_info", "agent_list_models", "omp_session_stats",
        "ai_prompt_baseline", "ai_tool_catalog"
    };
    if (method == "agent_steer") return BackgroundLane::Control;
    for (const char* name : general)
        if (method == name) return BackgroundLane::General;
    for (const char* name : service)
        if (method == name) return BackgroundLane::Service;
    for (const char* name : agent)
        if (method == name) return BackgroundLane::Agent;
    return BackgroundLane::None;
}

// Whether AsyncRpc runs the call beside the document queue.
inline bool leavesDocumentQueue(const std::string& method, const nlohmann::json& params) {
    if (params.is_object() && params.contains("doc_id")) return false;
    return backgroundLane(method) != BackgroundLane::None;
}

// Whether EngineClient gives the call its private per-thread connection.
inline bool isBackgroundQuery(const std::string& method, const nlohmann::json& params) {
    return leavesDocumentQueue(method, params) &&
           backgroundLane(method) != BackgroundLane::Control;
}

}  // namespace chudware_ipc
