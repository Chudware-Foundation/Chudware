#include "util/managed_tools.h"

#include <cstdlib>
#include <fstream>

#include <nlohmann/json.hpp>

namespace chudware::platform {

namespace fs = std::filesystem;

namespace {

fs::path environmentPath(const char* name) {
#ifdef _WIN32
    const std::wstring wide(name, name + std::char_traits<char>::length(name));
    const wchar_t* value = ::_wgetenv(wide.c_str());
#else
    const char* value = std::getenv(name);
#endif
    return value && *value ? fs::path(value) : fs::path();
}

constexpr const char* kPlatform =
#if defined(_WIN32)
    "windows-x86_64";
#elif defined(__APPLE__)
    "macos";
#else
    "linux-x86_64";
#endif

}  // namespace

fs::path managedToolsRoot() {
#ifdef _WIN32
    fs::path base = environmentPath("APPDATA");
    if (base.empty()) {
        const fs::path home = environmentPath("USERPROFILE");
        if (home.empty()) return {};
        base = home / "AppData" / "Roaming";
    }
#else
    fs::path base = environmentPath("XDG_DATA_HOME");
    if (base.empty()) {
        const fs::path home = environmentPath("HOME");
        if (home.empty()) return {};
        base = home / ".local" / "share";
    }
#endif
    return base / "Chudware" / "tools";
}

std::vector<fs::path> managedToolDirs(const fs::path& lockFile, const fs::path& root) {
    std::vector<fs::path> dirs;
    std::ifstream in(lockFile, std::ios::binary);
    const auto lock = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (!lock.is_object() || !lock.contains("tools")) return dirs;
    for (const auto& tool : lock["tools"]) {
        if (tool.value("platform", "") != kPlatform) continue;
        for (const auto& folder : tool.value("bin", std::vector<std::string>{}))
            dirs.push_back((root / fs::u8path(tool.value("name", "")) / fs::u8path(folder))
                               .lexically_normal()
                               .make_preferred());
    }
    return dirs;
}

void exposeManagedTools(const fs::path& executable) {
    const fs::path root = managedToolsRoot();
    if (root.empty()) return;
    const auto dirs =
        managedToolDirs(executable.parent_path() / "assets" / "tools.lock.json", root);
#ifdef _WIN32
    const wchar_t* current = ::_wgetenv(L"PATH");
    std::wstring path = current ? current : L"";
    constexpr wchar_t separator = L';';
#else
    const char* current = std::getenv("PATH");
    std::string path = current ? current : "";
    constexpr char separator = ':';
#endif
    for (const auto& dir : dirs) {
        if (path.find(dir.native()) != path.npos) continue;  // inherited from a parent
        if (!path.empty() && path.back() != separator) path += separator;
        path += dir.native();
    }
#ifdef _WIN32
    ::_wputenv_s(L"PATH", path.c_str());
#else
    ::setenv("PATH", path.c_str(), 1);
#endif
}

}  // namespace chudware::platform
