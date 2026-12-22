// First-run guided tour: a click-through spotlight over the real app chrome.
//
// Each step dims the window except one region (a title-bar chip, the workspace tabs, the ribbon,
// a pinned column, the viewport, the status bar) and explains it in a callout card with Back /
// Next / Skip. Workspace steps switch to that workspace so the ribbon shows its real tools.
// The tour opens once, after the first-run setup wizard closes; the gate is config.json
// startup_tour.completed_version. File > Guided tour restarts it.
#pragma once

#include "imgui.h"

struct AppState;

namespace ui {

inline constexpr int kStartupTourVersion = 1;

// Publish where a tour target was drawn this frame (screen pixels). Cheap; call from the code
// that draws the target. An anchor not published this frame or the last counts as absent, and
// its step falls back to a centered card.
void tourAnchor(const char* key, ImVec2 min, ImVec2 max);

// Keep the keyboard from the app while the tour is up. Call once per frame, right after
// ImGui::NewFrame and before anything reads keys.
void holdStartupTourKeyboard();

// Draw the tour over everything else. Call once per frame, after all other windows.
void drawStartupTour(AppState& st);

// Open (or restart) the tour at `step` (the CHUDWARE_SHOT=startup_tour capture opens each step).
void startStartupTour(int step = 0);

int startupTourStepCount();

bool startupTourActive();

}  // namespace ui
