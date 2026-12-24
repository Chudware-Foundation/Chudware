// CHUDWARE_SHOT=simvisual: what the simulation views show, checked against what was set and solved.
//
// Builds a bracket with sharp corners, an inside corner and through-holes, then sets up every study
// type that takes conditions on it through the same record edits as the pane. Each setup is
// captured; the studies with a built-in solver are then run and their result captured. For a
// result the scenario also reads the rendered pixels back:
//   * surface: a grid of view rays meets the undeformed result where it meets the CAD body, and at
//     the same depth (corners, holes and edges);
//   * colour: the pixel of a ray has the legend colour of the solved value at that place.
//
// Env: CHUDWARE_SIMVISUAL_ONLY (comma-separated name parts), CHUDWARE_SIMVISUAL_OUT (default
// $CHUDWARE_REPO/scratch/simvisual). Writes NN_<state>.png and report.json; exits non-zero when a
// setup, a run or a check fails.
#pragma once

struct AppState;

namespace ui {

void simVisualTick(AppState& st);
bool simVisualEndFrame(AppState& st, int dw, int dh, bool& breakLoop);

}  // namespace ui
