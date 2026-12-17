// Copilot agent overview: the live orchestration block pinned just above the composer — one
// compact row per sub-agent of the viewed conversation (status, name, brief, ticking elapsed,
// tool calls, last step; nested children indented; click shows its recent steps inline) and the
// conversation's persistent todo list ("phase · k/N" checklist, active item highlighted, done
// items struck through). Open while the conversation runs, a one-line summary when idle; the
// user's disclosure choice holds until the next run starts.
//
// Sources: the AgentDag execution trace (ui/ai/agent_dag.h — live events, else the persisted
// trace / transcript reconstruction) and the newest PlanState in the viewed transcript, which
// stays shown across turns until every item is closed. Both persist with the conversation.
// GL thread only.

#pragma once

struct AppState;
struct PlanState;

namespace ui {

// Draws nothing (zero height) when the viewed conversation has neither sub-agents nor an open
// todo list. `width` is the block's width in px (the composer column's content width).
void drawAgentOverview(AppState& st, float width);

// True while the docked block shows `plan`'s todo list (it is the newest plan with real items in
// the viewed transcript, and the run is live or the list still has open items). The inline plan
// card then leaves the checklist to the dock instead of listing the same tasks twice.
bool agentOverviewShowsTodos(const AppState& st, const PlanState& plan);

// Set by a chat surface while it draws its log when the docked block sits under that log (the
// Copilot column); the AI workspace's log has no dock and keeps the full plan card.
extern bool gChatLogHasTaskDock;

}  // namespace ui
