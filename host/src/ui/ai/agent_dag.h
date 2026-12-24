// Per-conversation agent execution trace: the tree of the main agent and every sub-agent, plus a
// bounded, labeled step timeline per agent (thinking, tool calls, prose, steers, compaction,
// retries, run boundaries). Built from the drained orch_* events; a conversation with no
// recorded events falls back to its persisted activity rows. GUI/drain thread only.

#pragma once
#include <string>
#include <vector>
#include <functional>
#include <cstdint>
#include <nlohmann/json.hpp>
#include "ui/copilot/subrun_usage.h"
struct AppState;
namespace ui {
struct AgentDagSummary {
    std::string runId;
    int toolCount = 0, thoughtCount = 0, ctxCount = 0;
    bool empty = true;
};
// Called by the streamed JobState event drain after stripping the "orch_" prefix. Attribution:
// `subagent_id` names the owning sub-agent; events without it belong to the main agent.
void feedAgentDagEvent(const std::string& convId, const std::string& kind,
                       const nlohmann::json& data);
// Returns null for an unseen conversation; restoration ignores records of an older schema.
nlohmann::json agentDagToJson(const std::string& convId);
uint64_t agentDagRevision(const std::string& convId);
std::function<nlohmann::json()> agentDagSnapshot(const std::string& convId);
void agentDagFromJson(const std::string& convId, const nlohmann::json& j);
// Drop every trace of a deleted conversation.
void agentDagForget(const std::string& convId);
AgentDagSummary agentDagSummary(const std::string& convId);

// One timeline step, copied out.
struct AgentTraceStep {
    unsigned long long uid = 0;   // unique within the conversation's trace; 0 = none
    unsigned long long rev = 0;   // bumps whenever the step changes (live tool completion)
    std::string kind;             // "Tool call", "Thinking", "Reply", "Steer", ...
    std::string title, target, detail, error, status;
    int durationMs = -1;
    double ts = 0.0;              // epoch seconds
};

// One sub-agent of a conversation's trace (the main agent is never listed), copied out for the
// lists of agents. Live events when any were recorded, else the saved transcript.
struct AgentTraceAgent {
    std::string id, parent, name, brief, model, note;
    std::string status;           // running | done | failed | cancelled | stopped | ...
    double startTs = 0.0, endTs = 0.0;   // epoch seconds; endTs 0 while running
    int toolCount = 0, failCount = 0;
    copilot::SubRunUsage usage;   // run totals from the latest sub-agent progress frame; zero until one arrives
    std::string lastStep;         // "Tool call · add_features" — the newest step, one line
    double lastStepTs = 0.0;
    int depth = 1;                // tree depth: 1 = spawned by the main agent
};
// Tree order (parents before children). Empty when the conversation has no trace.
void agentTraceSubagents(AppState& st, const std::string& convId,
                         std::vector<AgentTraceAgent>& out);
// The newest `maxSteps` steps of `agentId` (oldest first), copied out for compact inline views.
// Empty when the trace has no such agent.
void agentTraceRecentSteps(AppState& st, const std::string& convId, const std::string& agentId,
                           size_t maxSteps, std::vector<AgentTraceStep>& out);
}  // namespace ui
