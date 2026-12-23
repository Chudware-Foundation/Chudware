// cef/cef_win_main.cpp — how a CEF program starts on Windows.
//
// Built only with CHUDWARE_ENABLE_CEF (design: docs/design/cef_webview.md).
//
// CEF's Windows sandbox needs every process of the browser to run one small program, its
// "bootstrap" executable, which holds the sandbox code. chudware.exe is that program with
// Chudware's icons and version (tools/cef_program.cpp); it loads the DLL of its own name
// from its own folder and calls the RunWinMain exported here.
#include <windows.h>

#include <corecrt_startup.h>

#include <cstdio>
#include <cwchar>

#include "include/cef_sandbox_win.h"

#include "cef_app.h"
#include "cef_platform.h"

int chudwareMain(int argc, char** argv);

extern "C" CEF_BOOTSTRAP_EXPORT int RunWinMain(HINSTANCE, LPWSTR, int, void* sandbox_info,
                                               cef_version_info_t*) {
    ui::cef_platform::set_sandbox_info(sandbox_info);
    // A Chromium child process: the sandboxed ones load chudware_cef_helper.dll instead,
    // but the others always load the program's own DLL.
    if (std::wcsstr(GetCommandLineW(), L" --type="))
        return ui::cef::execute_subprocess(0, nullptr);

    // What the C runtime does for a program that has its own main(): arguments in the
    // process code page (UTF-8), and abort() reporting to stderr instead of a dialog.
    _set_app_type(_crt_console_app);
    _configure_narrow_argv(_crt_argv_unexpanded_arguments);
    const int code = chudwareMain(__argc, __argv);
    std::fflush(nullptr);
    return code;
}

extern "C" BOOL WINAPI _DllMainCRTStartup(HINSTANCE, DWORD, LPVOID);

// The linker's entry point for these DLLs (cmake/cef.cmake). When the process ends, static
// destructors must not run: Windows has already stopped the threads that use those objects.
// An executable leaves with _Exit for that, but a DLL is still told that the process ends.
extern "C" BOOL WINAPI ChudwareDllStartup(HINSTANCE module, DWORD reason, LPVOID process_ends) {
    if (reason == DLL_PROCESS_DETACH && process_ends) return TRUE;
    return _DllMainCRTStartup(module, reason, process_ends);
}
