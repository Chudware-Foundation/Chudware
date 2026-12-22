// PLM quickbar — the per-document PLM controls outside the PLM workspace.
//
// The status bar shows team presence (a teammate's editing lock, the live session).
// The feature tree's revision badge opens a popover to Checkpoint / Release / edit
// together / open the Project Hub, without switching to the PLM workspace. Editing
// a Released document auto-branches to a new-revision draft silently, with an
// actionable "Discard draft" toast (locked design decision). Self-resolves the
// active document's item on document change (event-driven — never a per-frame RPC).
#pragma once

#include <string>

struct AppState;

namespace ui {

// Draw the presence chips inline in the status bar, and pace the live co-editing
// session. Draws nothing in the PLM workspace (the hub is already showing) or when
// the active document has no teammate lock and no live session.
void drawPlmPresence(AppState& st);

// True when the active document is a tracked item. The two badge functions below
// describe that item; call them only after this returned true.
bool plmActiveDocTracked(AppState& st);
// "<rev> · <lifecycle>", with " *" for changes since the last checkpoint.
std::string plmDocBadgeText();
// The badge as a button that opens the document's PLM popover.
void drawPlmDocBadge(AppState& st);

// Record a just-completed save into project history when auto-record is on
// (contract plm.md auto_commit). Guards: a resolvable project folder + the saved
// path under it + the cached auto_commit flag. Async, never blocks or fails the
// save; a failure surfaces one Warn toast. *savedAbsPath* is the absolute path
// that was just written.
void plmAutoRecordSave(AppState& st, const std::string& savedAbsPath);
// Spool a just-written file for the optional Box.com mirror. Gated by the persisted
// Box enable flag and a non-empty path; asynchronous and never affects save success.
void boxMirrorNotifySave(AppState& st, const std::string& savedAbsPath);

}  // namespace ui
