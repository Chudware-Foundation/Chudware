// Shared between the CAM workspace files (cam_panel, cam_inspector, cam_dialogs) only. The job
// state itself stays in cam_panel.cpp.
#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "cam_mirror.h"

struct AppState;

namespace ui {
namespace camui {

// A two-column "label | value" table; end it with ImGui::EndTable(). Fixed shares, because
// sizing by content collapses the columns on a table's first frame.
bool beginFieldTable(const char* id);

// ---- the open job (cam_panel.cpp) ----
const CamMirror& mirror();
const std::string& docId();
bool busy();
const std::string& status();
void setStatus(const std::string& text);
std::string currentDialect();
const std::string& sourceModel();        // the part operations are read from, "" for none
const std::vector<std::string>& postDialects();

// The selected setup / operation, nullptr when none is.
const CamSetupRow* selectedSetup();
const CamOpRow* selectedOp();
void selectSetup(const std::string& setupId);
void selectOp(const std::string& opId);

// Synchronous engine call for cheap job edits; false leaves the reason in the status line.
bool call(AppState& st, const char* method, const nlohmann::json& params, nlohmann::json& out);
// Asynchronous call that marks the job busy. `done` is dropped when the job changed meanwhile;
// a failure is reported in the status line and `done` is not called.
void callAsync(AppState& st, const char* method, nlohmann::json params, const std::string& status,
               std::function<void(const nlohmann::json&)> done);
// Apply job edits; true when the engine took them.
bool applyOps(AppState& st, const nlohmann::json& ops);
// Re-read the job after an engine call that edited it on its own.
void reload(AppState& st);
// Make engine job `docId` the open one. A `path` marks it saved there.
void adoptJob(AppState& st, const std::string& docId, const nlohmann::json& tree,
              const std::string& path);
// Open an empty job when there is none; `post` is its G-code flavor.
bool ensureJob(AppState& st, const char* post);
bool unsaved();                        // has edits no .cam+ file holds
const std::string& jobPath();
void markSaved(const std::string& path);
// The Part document the job machines; false leaves the reason in the status line.
bool sourcePart(AppState& st, std::string& docId, std::string& title);
// The Part document in the active tab.
bool openPart(AppState& st, std::string& docId, std::string& title);

// Materials and library lists, loaded on first use.
const std::vector<std::pair<std::string, std::string>>& materials(AppState& st);   // id, name

// ---- file helpers (cam_dialogs.cpp) ----
// Save `text` where the user picks (a browser download on the web). `path` receives the file.
bool saveTextAs(const char* filter, const char* ext, const std::string& name,
                const std::string& text, std::string* path = nullptr);
// Pick a file; "" when cancelled or dialogs are off (CHUDWARE_NO_FILE_DIALOGS).
std::string pickOpen(const char* filter);
std::string pickSave(const char* filter, const char* ext, const std::string& name);

// ---- inspectors (cam_inspector.cpp) ----
void drawOperationInspector(AppState& st);
void drawSetupInspector(AppState& st);

// ---- job commands and dialogs (cam_dialogs.cpp) ----
// True when `cmd` was one of its commands.
bool handleDialogCommand(AppState& st, const std::string& cmd);
void drawDialogs(AppState& st);
void undo(AppState& st, bool redo);

}  // namespace camui
}  // namespace ui
