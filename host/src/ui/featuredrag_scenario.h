// CHUDWARE_SHOT=featuredrag: dragging an extrusion's depth arrow, measured frame by frame.
//
// Builds a plate with a grid of through-holes and a sketch on its top face, all through the real
// worker, then drags the on-screen depth arrow with injected pointer input:
//
//   create   Extrude form on the top sketch: drag the new boss up, back down, and release
//   edit     Edit Feature on the plate, which every hole is downstream of: the same drag
//   cut, mid_plane   the same on a pocket (its floor moves down) and a mid-plane pad (half as far)
//
// While the pointer moves it records, for every presented frame:
//   shown height   the dragged face as drawn, against the height under the pointer
//   view shift     how far a fixed corner of the model moved on screen (0: the camera held still)
//   left pane      whether the FeatureManager column or the status bar under it changed anywhere but in the depth field
//                  (CHUDWARE_FEATUREDRAG_PIXELS=0 skips the read-back, for clean frame times)
//
// Self-checking: the released depth must be what the engine holds, and the drag must keep up,
// hold the camera still and leave the text of the left pane alone. Writes report.json and
// screenshots to CHUDWARE_FEATUREDRAG_OUT (default $CHUDWARE_REPO/scratch/featuredrag) and exits
// non-zero on a failed check. CHUDWARE_FEATUREDRAG_HOLES is the grid side (at least 6; the cost of
// a rebuild grows with it). Run it isolated like CHUDWARE_SHOT=frameperf.
#pragma once

struct AppState;

namespace ui {

// Advance the scenario (no-op unless CHUDWARE_SHOT=featuredrag). Once per frame before NewFrame().
void featureDragTick(AppState& st);
// After rendering: read back, swap, and on completion write the report. True when the scenario
// owns the frame; breakLoop is set once the report is written.
bool featureDragEndFrame(AppState& st, int width, int height, bool& breakLoop);

}  // namespace ui
