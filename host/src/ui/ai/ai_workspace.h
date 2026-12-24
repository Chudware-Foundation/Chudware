// AI workspace: the session list on the left, the chat in the middle, the session overview on the
// right. The middle shows the session's main chat, or the chat of one of its sub-agents
// (ui/ai/subagents.h) with a banner that says so. A window too narrow for three columns keeps the
// chat and swaps the others in.
#pragma once

struct AppState;

namespace ui {

// Draws the full workspace body (no Begin/End of its own — app.cpp hosts it in one borderless
// window spanning the central band, same pattern as drawPlmWorkspace / drawPartsLibraryWorkspace).
// Safe to call every frame; degrades to informative empty-states when services are not running.
void drawAiWorkspace(AppState& st);

}  // namespace ui
