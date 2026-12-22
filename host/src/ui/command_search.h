// Chudware command search. Opened by the title bar's Search button and Ctrl+P.
#pragma once

struct AppState;

namespace ui {

// Draw the command search window while st.showCommandSearch is true: one ranked list of ribbon
// commands, File / View actions and settings pages. Commands run through st.ribbonDispatch;
// settings open the Settings dialog at the matching route. ESC or running a result closes it.
void drawCommandSearch(AppState& st);

}  // namespace ui
