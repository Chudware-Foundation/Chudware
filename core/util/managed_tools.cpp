#include "util/managed_tools.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "util/platform_paths.h"

namespace chudware::platform {

namespace fs = std::filesystem;

namespace {

fs::path environmentPath(const char* name) { return fs::u8path(environmentUtf8(name)); }

constexpr const char* kPlatform =
#if defined(_WIN32)
    "windows-x86_64";
#elif defined(__APPLE__)
    "macos";
#else
    "linux-x86_64";
#endif

void setEnvironment(const char* name, const fs::path::string_type& value) {
#ifdef _WIN32
    ::_wputenv_s(std::wstring(name, name + std::char_traits<char>::length(name)).c_str(),
                 value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

// "%ProgramFiles%\KiCad" with its variables filled in, or "" when one of them is not set.
std::string expandVariables(const std::string& text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const std::size_t end = text[i] == '%' ? text.find('%', i + 1) : std::string::npos;
        if (end == std::string::npos) { out += text[i]; continue; }
        const std::string value = environmentUtf8(text.substr(i + 1, end - i - 1).c_str());
        if (value.empty()) return {};
        out += value;
        i = end;
    }
    return out;
}

// The numbers in a folder name, so that 10.0 sorts after 9.0.
std::vector<unsigned long> versionNumbers(const fs::path& folder) {
    const std::string name = folder.u8string();
    std::vector<unsigned long> numbers;
    for (std::size_t i = 0; i < name.size();) {
        if (name[i] < '0' || name[i] > '9') { ++i; continue; }
        char* end = nullptr;
        numbers.push_back(std::strtoul(name.c_str() + i, &end, 10));
        i = static_cast<std::size_t>(end - name.c_str());
    }
    return numbers;
}

bool touch(const fs::path& file) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream out(file);
    return static_cast<bool>(out.flush());
}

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

fs::path installedCopyDir(const std::vector<std::string>& patterns) {
    for (const std::string& pattern : patterns) {
        const std::string text = expandVariables(pattern);
        if (text.empty()) continue;
        fs::path before, after;  // around the one '*', which stands for a version folder
        bool star = false;
        for (const fs::path& part : fs::u8path(text)) {
            if (part == "*") star = true;
            else (star ? after : before) /= part;
        }
        std::error_code ec;
        if (!star) {
            if (fs::is_regular_file(before, ec)) return before.parent_path();
            continue;
        }
        std::vector<fs::path> folders;
        for (fs::directory_iterator it(before, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code none;
            if (fs::is_regular_file(it->path() / after, none)) folders.push_back(it->path().filename());
        }
        if (folders.empty()) continue;
        const auto newest = std::max_element(folders.begin(), folders.end(),
            [](const fs::path& a, const fs::path& b) { return versionNumbers(a) < versionNumbers(b); });
        return (before / *newest / after).parent_path();
    }
    return {};
}

std::vector<fs::path> managedToolDirs(const fs::path& lockFile, const fs::path& root) {
    std::vector<fs::path> dirs;
    std::ifstream in(lockFile, std::ios::binary);
    const auto lock = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (!lock.is_object() || !lock.contains("tools")) return dirs;
    for (const auto& tool : lock["tools"]) {
        if (tool.value("platform", "") != kPlatform) continue;
        const fs::path own = installedCopyDir(tool.value("installed_at", std::vector<std::string>{}));
        if (!own.empty()) dirs.push_back(fs::path(own).make_preferred());
        for (const auto& folder : tool.value("bin", std::vector<std::string>{})) {
            fs::path dir = (root / fs::u8path(tool.value("name", "")) / fs::u8path(folder)).lexically_normal();
            if (!dir.has_filename()) dir = dir.parent_path();  // "." leaves a trailing separator
            dirs.push_back(dir.make_preferred());
        }
    }
    return dirs;
}

void exposeManagedTools(const fs::path& executable) {
    if (packagedApp()) setEnvironment("CHUDWARE_STORE_PACKAGE", fs::path("1").native());
    const fs::path root = managedToolsRoot();
    if (root.empty()) return;
    const auto dirs =
        managedToolDirs(executable.parent_path() / "assets" / "tools.lock.json", root);
    if (dirs.empty()) return;
#ifdef _WIN32
    constexpr wchar_t separator = L';';
#else
    constexpr char separator = ':';
#endif
    fs::path::string_type path = environmentPath("PATH").native();
    for (const auto& dir : dirs) {
        // Already there when a parent did this.
        if ((separator + path + separator).find(separator + dir.native() + separator) != path.npos) continue;
        if (!path.empty() && path.back() != separator) path += separator;
        path += dir.native();
    }
    setEnvironment("PATH", path);
}

SetupChoice setupChoice(const fs::path& root, bool packaged) {
    std::error_code ec;
    const bool off = fs::exists(root / "setup-off", ec);
    if (packaged && !fs::exists(root / "setup-agreed", ec))
        return off ? SetupChoice::Declined : SetupChoice::NotAsked;
    return off ? SetupChoice::Paused : SetupChoice::Running;
}

bool chooseSetup(const fs::path& root, bool packaged, bool run) {
    if (!run) return touch(root / "setup-off");
    if (packaged && !touch(root / "setup-agreed")) return false;
    std::error_code ec;
    fs::remove(root / "setup-off", ec);
    return !ec;
}

std::string toolNotReady(const std::string& tool, const std::string& elsewhere,
                         const char* overrideVariable) {
    const std::string value = environmentUtf8(overrideVariable);
    if (value.empty()) return toolNotReady(tool, elsewhere);
    return tool + " cannot start: " + overrideVariable + " is set to \"" + value +
           "\", which is not a working copy of it. Correct or remove that setting.";
}

}  // namespace chudware::platform
