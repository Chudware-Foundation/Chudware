// Manufacture/CAM integrated workspace surfaces and native viewport overlay state.
#pragma once

#include <string>
#include <vector>

#include "imgui.h"
#include <nlohmann/json.hpp>

struct AppState;
struct Mesh;  // fwd (host/src/mesh.h, global namespace)

namespace ui {

struct CamBackplot;  // fwd (cam_mirror.h)
struct CommandContext;

// Adopt an existing CAM job doc (for example one built by cam_program).
void camLoadJob(AppState& st, const std::string& docId);
// Open a .cam+ job file.
void camOpenJob(AppState& st, std::string path);
// Undo / redo the last job edit.
void camUndoRedo(AppState& st, bool redo);
bool camOwnsUndo(const AppState& st);   // Manufacture is open and has a job
// Route Manufacture ribbon commands against the integrated workspace selection.
void camHandleCommand(AppState& st, const std::string& cmd);
// Copy job, setup, busy and source facts without invoking the engine.
void camPopulateCommandContext(const AppState& st, CommandContext& context);

// Integrated left-rail bodies. They draw inside their caller's surface (no Begin/End).
void drawCamTreeBody(AppState& st);
void drawCamOutputBody(AppState& st);
// Manufacture dialogs, and the modal that holds back incomplete posts until explicitly approved.
void camDrawPostConfirm(AppState& st);

// Active classified toolpath geometry for the native viewport overlay.
const CamBackplot* camActiveBackplot();

// ---- viewport playhead (wave 3: animated material-removal sim in the 3D view) ----
// Adopt a cam_simulate response into the playhead state (async callback + headless scenarios).
void camAdoptSimResult(const nlohmann::json& result);
// Adopt a cam_generate response into the backplot (headless scenarios; normal path is async).
void camAdoptToolpaths(const nlohmann::json& result);
// True when the visible native path overlay has playback geometry.
bool camSimHudActive();
// Frame index for the current playT (-1 = no frames).
int camCurrentFrameIndex();
// Sim generation — changes whenever a new sim result is adopted (aux-mesh cache key).
int camSimGen();
// Rebuild + return the remnant-stock mesh for the current frame index.
bool camFrameMeshFor(int idx);
const Mesh& camFrameMesh();
// Tool pose interpolated at playT; false when no toolpath geometry exists.
bool camToolPoseAt(double t, float outPos[3]);
double camPlayTotalTime();
double camPlayT();
// Viewport-local controls and telemetry; all geometry remains in the native renderer.
void camDrawViewportHud(AppState& st, const ImVec2& vpMin, const ImVec2& vpSize);

// ---- bottom-anchored viewport HUD rect (obstacle seam) ------------------------------------------
// The playback card pins to the bottom CENTRE of the viewport, i.e. straight across the row the
// orientation triad anchors in. camDrawViewportHud publishes the card's real screen rect every
// frame it draws (publishViewportHudRect); the triad block in viewport_panel.cpp reads
// viewportHudRect() and slides/lifts around it, and feeds the same anchor to the
// model-dimensions pill above it. Frame-stamped exactly like ui::overlayColumnHeight /
// ui::evalRibbonDock, so a workspace switch (nobody publishing) drops back to `valid == false`
// one frame later and the triad returns to its plain bottom-left anchor — a stale rect can never
// deflect it forever.
struct ViewportHudRect { float minX = 0, minY = 0, maxX = 0, maxY = 0; bool valid = false; };
void publishViewportHudRect(float minX, float minY, float maxX, float maxY);
ViewportHudRect viewportHudRect();
// Shot-only: park the playhead at a fraction of total time.
void camDebugSetPlayhead(float frac);
// Shot-only: select the Job Setup row with library machine `id` (and toolhead) in the picker.
void camDebugShowMachine(const std::string& id, const std::string& head);
// Shot-only: open the editor of the first tool ("tool"), the stock ("stock"), the first
// operation ("operation") or the setup ("setup").
void camDebugShowEditor(const std::string& which);
// Cached stock-box overlay geometry for the selected setup.
bool camStockBoxVisible();
const std::vector<float>* camStockBoxSegments();

}  // namespace ui
