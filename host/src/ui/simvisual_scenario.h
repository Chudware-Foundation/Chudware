// CHUDWARE_SHOT=simvisual: what the simulation views show, checked against what was set and solved.
//
// Builds a bracket with sharp corners, an inside corner and through-holes, then sets up every study
// type that takes conditions on it through the same record edits as the pane. Each setup is
// captured; the studies with a built-in solver are then run and their result captured. For a
// result the scenario also reads the rendered pixels back:
//   * surface: a grid of view rays meets the undeformed result where it meets the CAD body, and at
//     the same depth (corners, holes and edges);
//   * colour: the pixel of a ray has the legend colour of the solved value at that place, with the
//     pointer resting on the part;
//   * mark: the ring at the highest or lowest value stands on that value, or says "far side";
//   * legend: its bar, title, unit, range and notes, as captured;
//   * lines in a flow: the colour of the solved speed, and no point inside the part;
//   * parts that touch, in a static and in a contact study: each joint is marked on the faces that
//     touch and each weld on its seam, and a resting block presses with the load on it;
//   * a board: the components stand, and heat it, where they are placed;
//   * pipes: the pressure and speed of the network solve along them, and the ends and the pressure
//     profile of the pipe CFD;
//   * a study that is saved, closed and opened again still shows the warnings of its solver.
// Thermal CFD needs OpenFOAM: only its setup is captured.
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
