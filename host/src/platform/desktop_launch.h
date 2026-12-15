#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace platform {

// GUI identity only. The daemon and its clients still use the installed engine path.
inline std::string guiInstallPath(const std::string& executable) {
#ifdef __linux__
    // A FUSE mount is unique per launch. Only use the stable AppImage path when
    // we are actually its GUI, not a native install inheriting another app's env.
    const char* image = std::getenv("APPIMAGE");
    const char* dir = std::getenv("APPDIR");
    std::error_code ec;
    if (image && image[0] == '/' && dir && dir[0] == '/' &&
        std::filesystem::equivalent(executable, std::filesystem::path(dir) / "usr/bin/chudware", ec) &&
        std::filesystem::is_regular_file(image, ec))
        return image;
#endif
    return executable;
}

#ifdef _WIN32
// Explorer gives us UTF-16. The CRT's narrow argv may have lost characters
// before we can even check that the document exists.
inline std::string windowsDocumentArg(const wchar_t* commandLine) {
    int count = 0;
    LPWSTR* args = CommandLineToArgvW(commandLine, &count);
    if (!args) return {};
    std::filesystem::path path(count > 1 ? args[1] : L"");
    LocalFree(args);
    if (path.empty() || path.native().front() == L'-') return {};
    std::error_code ec;
    path = std::filesystem::absolute(path, ec);
    if (ec || !std::filesystem::exists(path, ec)) return {};
    return path.u8string();
}
#endif

}  // namespace platform
