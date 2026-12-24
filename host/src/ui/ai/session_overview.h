// The AI workspace's right column: what this session is working on.
//
// Top to bottom: a live preview of the open document, what the session is doing now, its plan,
// its sub-agents (each opens its own chat in the centre column), the files it produced, how much
// of the context window it has used, and the document's checkpoints. A section with nothing to
// say is left out.
#pragma once

struct AppState;

namespace ui {

// Draws into the current window; the host column scrolls.
void drawSessionOverview(AppState& st);

}  // namespace ui
