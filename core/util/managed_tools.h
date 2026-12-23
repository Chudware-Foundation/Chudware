// The helper programs Chudware sets up for the user (services/installer/tool_setup.py).
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace chudware::platform {

// <appdata>/Chudware/tools, or an empty path without a home directory.
std::filesystem::path managedToolsRoot();

// The folder of a copy the user installed: the first of the lock file's `installed_at`
// patterns that names a file. %VARIABLE% is filled in, and a `*` folder is the newest version.
// Empty when there is none. tool_setup.installed_copy is the same in Python.
std::filesystem::path installedCopyDir(const std::vector<std::string>& patterns);

// The folders of the programs tools.lock.json names for this platform: for each one the
// user's own copy, when there is one, and then ours, installed yet or not.
std::vector<std::filesystem::path> managedToolDirs(const std::filesystem::path& lockFile,
                                                   const std::filesystem::path& root);

// Append those folders to this process's PATH, after what is there, so every lookup here and
// in child processes finds them. Call once at start, before other threads read the
// environment. `executable` is the running program: the lock file ships in its assets/.
void exposeManagedTools(const std::filesystem::path& executable);

// Whether setup installs `tool` on this platform. On Linux it does not install these yet, under
// the names the callers use: the gaps in scripts/release_tools.json
// (services/installer/test_tool_setup.py checks that none of them has a Linux download).
inline bool setUpHere([[maybe_unused]] const std::string& tool) {
#if defined(_WIN32)
    return true;
#elif defined(__APPLE__)
    return false;
#else
    for (const char* gap : {"CalculiX", "Git", "openocd", "qemu-system-arm"})
        if (tool == gap) return false;
    return true;
#endif
}

// What to tell the user when a part that ships inside Chudware does not load: its files are missing
// or damaged, which a restart does not repair.
inline std::string builtInNotLoaded(const std::string& part) {
    return part + " is part of Chudware but could not be loaded. Repair Chudware under Settings > Diagnostics.";
}

// What to tell the user when a helper program is missing. Where setup installs it, nobody is
// asked to find it; `elsewhere` is the text for where it does not.
inline std::string toolNotReady(const std::string& tool, const std::string& elsewhere) {
    if (!setUpHere(tool)) return elsewhere;
    return tool + " is not ready yet. Chudware sets it up by itself; the status bar shows the progress.";
}

// The same for a program that `overrideVariable` can point somewhere else. When it is set, it
// is what is wrong, so the message names it.
std::string toolNotReady(const std::string& tool, const std::string& elsewhere,
                         const char* overrideVariable);

}  // namespace chudware::platform
