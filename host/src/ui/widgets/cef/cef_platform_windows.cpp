// cef/cef_platform_windows.cpp — Windows half of the CEF platform seam.
// Compiled only with CHUDWARE_ENABLE_CEF (design: docs/design/cef_webview.md).
#include "cef_platform.h"

#include <windows.h>
#include <shlobj.h>   // SHGetFolderPathA, CSIDL_LOCAL_APPDATA

#include <cstdlib>
#include <string>

namespace ui::cef_platform {

CefMainArgs main_args(int /*argc*/, char** /*argv*/) {
    // Windows CEF ignores argc/argv and takes the module handle.
    return CefMainArgs(::GetModuleHandle(nullptr));
}

std::string executable_dir() {
    char buf[MAX_PATH];
    const DWORD n = ::GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n == MAX_PATH) return ".";
    std::string p(buf, n);
    const auto slash = p.find_last_of("\\/");
    return slash == std::string::npos ? std::string(".") : p.substr(0, slash);
}

std::string helper_path() { return {}; }

namespace {
bool g_daemon_process = false;
void* g_sandbox_info = nullptr;
}  // namespace

void set_sandbox_info(void* info) { g_sandbox_info = info; }
void* sandbox_info() { return g_sandbox_info; }

void prepare_child(CefRefPtr<CefCommandLine> cmd) {
    // The bootstrap program reads this only in a sandboxed process.
    cmd->AppendSwitchWithValue("module", "chudware_cef_helper");
}

void set_daemon_process(bool daemon) { g_daemon_process = daemon; }

std::string cache_root() {
    if (const char* ov = std::getenv("CHUDWARE_CEF_CACHE_ROOT"); ov && ov[0])
        return std::string(ov);
    const char* leaf = g_daemon_process ? "cef_cache_daemon" : "cef_cache_gui";
    char buf[MAX_PATH];
    if (SUCCEEDED(::SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf)))
        return std::string(buf) + "\\chudware\\" + leaf;
    if (const char* la = std::getenv("LOCALAPPDATA"); la && la[0])
        return std::string(la) + "\\chudware\\" + leaf;
    return executable_dir() + "\\" + leaf;   // last-resort fallback
}

void configure_settings(CefSettings&) {}   // the sandbox is on: see sandbox_info()

}  // namespace ui::cef_platform
