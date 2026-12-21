#include "platform/software_gl.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

#include "util/managed_tools.h"
#include "util/packaged_spawn.h"
#include "util/platform_paths.h"

namespace chudware::platform {
namespace {

constexpr wchar_t kUseMesa[] = L"CHUDWARE_SOFTWARE_GL";
constexpr wchar_t kWaitFor[] = L"CHUDWARE_SOFTWARE_GL_WAIT_PID";

// Mesa's folder once setup has finished it: the marker is written last.
std::filesystem::path mesaDir() {
    const auto dir = managedToolsRoot() / "mesa";
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(dir / ".chudware-tool.json", ec) ||
        !std::filesystem::exists(dir / "opengl32.dll", ec))
        return {};
    return dir;
}

std::wstring variable(const wchar_t* name) {
    wchar_t value[64] = {};
    const DWORD n = GetEnvironmentVariableW(name, value, 64);
    return n && n < 64 ? std::wstring(value, n) : std::wstring();
}

bool start(const std::wstring& program, std::wstring commandLine, DWORD flags, HANDLE* process) {
    PackagedStartupInfo startup;
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(program.c_str(), commandLine.data(), nullptr, nullptr, FALSE,
                        flags | startup.flags(), nullptr, nullptr, startup.get(), &info))
        return false;
    CloseHandle(info.hThread);
    if (process) *process = info.hProcess;
    else CloseHandle(info.hProcess);
    return true;
}

// The helper programs are not set up yet (the Store version sets them up after its first
// start, which never came this far): set up Mesa alone, telling the user meanwhile.
bool setUpMesa() {
    const auto exe = std::filesystem::u8path(executablePath());
    const std::wstring worker = (exe.parent_path() / "sidecars" / "chudware-worker.exe").wstring();
    HANDLE process = nullptr;
    if (!start(worker, L"\"" + worker + L"\" --module software-gl", CREATE_NO_WINDOW, &process))
        return false;
    // The note goes away with this process when Chudware starts again.
    std::thread([] {
        MessageBoxW(nullptr,
                    L"This computer's graphics driver has no OpenGL 3.3, so Chudware is setting up "
                    L"software graphics. It opens by itself in a minute.",
                    L"Chudware", MB_OK | MB_ICONINFORMATION);
    }).detach();
    WaitForSingleObject(process, 15 * 60 * 1000);
    CloseHandle(process);
    return !mesaDir().empty();
}

}  // namespace

void prepareSoftwareGl() {
    if (variable(kUseMesa) != L"1") return;
    if (const DWORD pid = std::wcstoul(variable(kWaitFor).c_str(), nullptr, 10)) {
        if (HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
            WaitForSingleObject(parent, 30 * 1000);
            CloseHandle(parent);
        }
        SetEnvironmentVariableW(kWaitFor, nullptr);
    }
    const auto dir = mesaDir();
    if (dir.empty()) return;
    // LOAD_WITH_ALTERED_SEARCH_PATH: its libgallium_wgl.dll comes from the same folder.
    if (!LoadLibraryExW((dir / "opengl32.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)) {
        std::fprintf(stderr, "chudware: Mesa's opengl32.dll did not load (error %lu)\n", GetLastError());
        return;
    }
    if (variable(L"GALLIUM_DRIVER").empty()) SetEnvironmentVariableW(L"GALLIUM_DRIVER", L"llvmpipe");
    std::fprintf(stderr, "chudware: drawing with software OpenGL (Mesa llvmpipe)\n");
}

bool restartWithSoftwareGl() {
    if (variable(kUseMesa) == L"1") return false;
    if (mesaDir().empty() && !setUpMesa()) return false;
    SetEnvironmentVariableW(kUseMesa, L"1");
    SetEnvironmentVariableW(kWaitFor, std::to_wstring(GetCurrentProcessId()).c_str());
    const std::wstring exe = std::filesystem::u8path(executablePath()).wstring();
    return start(exe, GetCommandLineW(), 0, nullptr);
}

}  // namespace chudware::platform
