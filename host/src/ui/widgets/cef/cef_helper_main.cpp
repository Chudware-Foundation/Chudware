// cef/cef_helper_main.cpp — the CEF subprocess helper (chudware_cef_helper).
//
// Built only with CHUDWARE_ENABLE_CEF (design: docs/design/cef_webview.md).
//
// CEF's render/GPU/utility processes run THIS code. Its whole job is to run
// CefExecuteProcess and return the code — it must never start the GUI. Keeping it
// apart from Chudware avoids dragging GLFW/GL init into every subprocess. It is an
// executable on Linux and, because of the sandbox, a DLL on Windows (cef_win_main.cpp).
#include "cef_app.h"

#ifdef _WIN32
int chudwareMain(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    return ui::cef::execute_subprocess(argc, argv);
}
