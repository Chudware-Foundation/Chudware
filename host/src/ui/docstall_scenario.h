// CHUDWARE_SHOT=docstall: document open and undo/redo, measured as GUI-thread frame work.
//
// Builds a plate with a grid of through-holes through the real worker, saves it and reopens the
// file the way a user does (ui::featureTreeOpenPath), adds a few features, then drives undo and
// redo with injected Ctrl+Z / Ctrl+Y: one step at a time, then a rapid alternating burst. It
// finishes with the open races: a second file opened as soon as the first one's tab appears, a
// switch back to that first tab, and a tab closed as soon as it appears. Each part runs under its
// own frame-stats phase (setup, open, history_setup, undo, redo, rapid, open_second, tab_back,
// close_in_flight), so CHUDWARE_FRAMESTATS shows which of them held the frame loop and in which
// section.
//
// Self-checking: the feature count and revision after every step, which document's mesh is on
// screen after every open, switch and close. Writes report.json (per-phase longest frame, time
// from request to mesh on screen per step) and exits non-zero on a failed check.
//
// Env: CHUDWARE_DOCSTALL_HOLES (grid side, default 10), CHUDWARE_DOCSTALL_STEPS (undo depth,
// default 6, at least 4), CHUDWARE_DOCSTALL_OUT (files + report directory, default
// $CHUDWARE_REPO/scratch/docstall). Run it isolated like CHUDWARE_SHOT=frameperf.
#pragma once

struct AppState;

namespace ui {

// Advance the scenario (no-op unless CHUDWARE_SHOT=docstall). Once per frame before NewFrame().
void docStallTick(AppState& st);
// After rendering: swap, and on completion write the report. True when the scenario owns the
// frame; breakLoop is set once the report is written.
bool docStallEndFrame(AppState& st, bool& breakLoop);

}  // namespace ui
