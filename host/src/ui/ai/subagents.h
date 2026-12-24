// The viewed session's sub-agents, and the chat of the one being read.
//
// The AI workspace shows either the main chat or ONE sub-agent's own chat in its centre column.
// This module owns that choice, the merged list the overview shows, and the sub-agent chat itself:
// its transcript (painted by the same code as the main chat), the banner that says whose chat it
// is, and the box that writes to that sub-agent.
#pragma once

#include <string>
#include <vector>

#include "ui/copilot/subrun_usage.h"

struct AppState;

namespace ui {

struct SubagentInfo {
    std::string id;           // what the runtime calls it; also names its chat
    std::string parent;       // "" or "main" = started by the main agent
    std::string name, task, model, note;
    std::string status;       // running | pending | paused | done | failed | stopped | ...
    std::string lastStep;     // newest step, one line
    double startTs = 0.0, endTs = 0.0;   // epoch seconds, 0 = unknown
    int tools = 0, fails = 0, depth = 1;
    copilot::SubRunUsage usage;
    bool live = false;        // still working (or paused): it can take a message
    bool paused = false;
    bool managed = false;     // kept by Chudware's own registry: it can also be paused
    bool earlier = false;     // from an earlier turn of this session, known by its chat only
};

// Once a frame while the AI workspace is shown: refresh the list and the chat being read.
void subagentsSync(AppState& st);

// The session's sub-agents, parents before children, earlier ones last.
const std::vector<SubagentInfo>& sessionSubagents();

// The sub-agent whose chat fills the centre column; null = the main chat.
const SubagentInfo* viewedSubagent();
// Read `id`'s chat; "" goes back to the main chat.
void viewSubagent(AppState& st, const std::string& id);

// The centre column while a sub-agent is viewed: banner, transcript and message box.
void drawSubagentChat(AppState& st);

// How it is doing, in one word: Working, Starting, Paused, Finished, Failed or Stopped.
std::string subagentStatusWord(const SubagentInfo& agent);

// Wall time it has worked, in seconds; negative when unknown.
double subagentElapsed(const SubagentInfo& agent);

}  // namespace ui
