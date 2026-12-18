// CHUDWARE_SHOT=sketchstall: sketching and form picking, measured as GUI-thread frame work.
//
// Builds a plate from a sketch, cuts a grid of through-holes in it and adds an empty sketch on
// its top face, all through the real worker. Then it does what a modelling user does, with
// injected pointer and key input going through the real tool code:
//
//   sk_enter     open the late sketch (every feature of the part is upstream of it)
//   sk_place     Line tool, one click at a time, each segment waited out
//   sk_rapid     four more segments clicked without waiting for the previous one to land
//   sk_drag      drag a free endpoint and release (the per-frame solve plus the commit)
//   sk_undo      Ctrl+Z then Ctrl+Y inside the sketch, each waited out
//   sk_burst     two Ctrl+Z and two Ctrl+Y pressed back to back
//   sk_exit      Finish the sketch
//   base_enter   open the plate's own profile sketch (every feature is downstream of it)
//   base_drag    drag a corner of the profile, so the plate changes size
//   base_undo    Ctrl+Z and Ctrl+Y of that drag, not waited out
//   base_exit    Finish it while those two are still on their way: the whole history rebuilds
//   pm_open      open the Fillet form
//   pm_pick      click two plate edges, each waited out until its preview is on screen
//   pm_pick_fast click two more edges, the second while the first one's preview is still
//                being built (the report says how many of them reached the form)
//   pm_hover     change the radius and sweep the pointer over the model during the rebuild
//   pm_cancel    Cancel the form
//
// Each part runs under its own frame-stats phase, so CHUDWARE_FRAMESTATS shows which of them
// held the frame loop and in which section (`sketch_engine_call` and `pick_resolve` are GL-thread
// time blocked on an engine round trip, `mesh_parse_wait` on a synchronous mesh parse).
//
// Self-checking: after every step the sketch the GUI holds is compared with the engine's own
// document (entity count, the dragged coordinates), so an edit that is lost, applied twice or
// applied out of order fails the run. Writes report.json (per phase: frames, longest frame,
// frames over 33 ms and over 100 ms; per step: time from the input to the result on screen) and
// exits non-zero on a failed check.
//
// Env: CHUDWARE_SKETCHSTALL_HOLES (grid side, default 6; the rebuild cost of every edit grows
// with it, so a large grid is the busy-engine case), CHUDWARE_SKETCHSTALL_WARMUP_MS (idle time
// before the first step, default 0: a small part is built before application startup has
// finished loading, and that work then lands in the first phases), CHUDWARE_SKETCHSTALL_OUT
// (report directory, default $CHUDWARE_REPO/scratch/sketchstall). Run it isolated like
// CHUDWARE_SHOT=frameperf.
#pragma once

struct AppState;

namespace ui {

// Advance the scenario (no-op unless CHUDWARE_SHOT=sketchstall). Once per frame before NewFrame().
void sketchStallTick(AppState& st);
// After rendering: swap, and on completion write the report. True when the scenario owns the
// frame; breakLoop is set once the report is written.
bool sketchStallEndFrame(AppState& st, bool& breakLoop);

}  // namespace ui
