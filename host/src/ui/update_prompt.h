#pragma once
// The dialog that offers a new version, and the title-bar button that opens it again.

struct AppState;

namespace ui {

// Whether a new version is waiting for the user to act.
bool updateOffered();

// Shows the dialog on the next frame, whatever the user answered before.
void openUpdatePrompt();

// Call once per frame. Opens by itself once per offer, when the user is not in the middle of
// something; "Later" keeps it closed until the next start or the next version.
void drawUpdatePrompt(AppState& st);

}  // namespace ui
