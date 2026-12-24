// Live preview of an open document, for the AI workspace.
//
// The AI workspace never leaves its own page when a document opens; it shows this instead. A part
// or assembly is rendered from the mesh its document session already holds and rendered again
// after every revision; a drawing, schematic or board is painted from its own document.
#pragma once

#include <string>

#include "imgui.h"

struct AppState;

namespace ui {
// Saved agent tabs belong by file location; never-saved tabs require their originating
// conversation's project directory. Missing provenance is not attributed to this project.
bool agentDocInProject(const std::string& path, const std::string& originProjectDir,
                       const std::string& activeProjectDir);

// Once per frame from the AI workspace: renders at most one pending preview texture,
// collects/starts at most one background AICM parse, and frees the previews of closed docs.
void docPreviewPump(AppState& st);

// Open doc tab `tabIdx` painted into [p0, p1] of the current window. A 3D document only queues
// its render here; the pump draws it and a later frame shows it.
void drawDocPreview(AppState& st, int tabIdx, ImVec2 p0, ImVec2 p1);

// Leave the AI page for the workspace that edits doc tab `tabIdx`.
void openDocInWorkspace(AppState& st, int tabIdx);

}  // namespace ui
