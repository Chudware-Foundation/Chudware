// Reverse Engineering workspace: full-viewport body for the "Reverse Eng" title-bar tab.
// Honest scan -> mesh -> AI -> parametric pipeline shell (contracts/reveng.md).
//
// Session list and summary move into workspace tabs when width is limited.
#pragma once

#include <string>

struct AppState;

namespace ui {

// Draws the full workspace body (no Begin/End of its own — app.cpp hosts it in one borderless
// window spanning the central band, same pattern as drawAiWorkspace / drawPartsLibraryWorkspace).
// Safe to call every frame; degrades to informative empty/blocked states when the reveng MCP
// tools are not registered. GL-thread only.
void drawRevEngWorkspace(AppState& st);

namespace reveng {
// The working folder (top-left selector) RE sessions belong to, sent as `project_dir` to every
// call that lists or creates sessions. Empty in the browser build, whose worker is already
// scoped to the signed-in workspace.
std::string revengProjectDir(AppState& st);
// Route a recognized video or Gaussian input from File/Open, the explorer, or a drop.
// Splat conversion and session creation are asynchronous.
void openSourceFile(AppState& st, const std::string& path);
// Gaussian-only reconstruction does not require CAD scale or produce a mesh.
// These async actions are shared by imported sources and live camera capture. Finish/cancel
// retain per-run intent through a pending start; finish also waits for accepted-image ingest.
// Teardown never redirects that intent to the next selected session.
void startGaussian(AppState& st, const std::string& sid, bool live,
                   const std::string& videoPath = "");
void finishGaussian(AppState& st, const std::string& sid);
void cancelGaussian(AppState& st, const std::string& sid);
bool liveGaussian();
void drawGaussianPanel(AppState& st);
}  // namespace reveng

// Release the resources the workspace holds outside the frame loop — currently the webcam
// device + its preview texture (ui::reveng::webcamCaptureShutdown) and the session-rail
// thumbnail index.
//
// INTEGRATION SEAM: app.cpp has no "workspace closed" callback, so nothing calls this on the edge
// where the user leaves the Reverse Eng tab; drawRevEngWorkspace self-heals by running it on
// re-entry after a frame gap, which reclaims the camera one frame late. Call it from app.cpp
// when activeWorkspace transitions AWAY from Workspace::ReverseEng (and once at shutdown, before
// the GL context is destroyed) to close the camera the instant the tab is left.
void revengWorkspaceTeardown();

}  // namespace ui
