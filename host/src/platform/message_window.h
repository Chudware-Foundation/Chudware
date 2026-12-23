#pragma once

#include <string>

namespace platform {

// Shows `text` in a small window of its own until the user closes it. It needs only this
// program and the system's window and OpenGL libraries: the font is built into Dear ImGui, and
// no installed file and no dialog program is read or started. Main thread only; the caller ends
// the process afterwards, because an app window that was open is hidden and stops drawing.
// False when no window can be opened.
bool showMessageWindow(const char* title, const std::string& text);

}  // namespace platform
