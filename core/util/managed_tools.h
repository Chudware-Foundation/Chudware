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
// in child processes finds them. In the Microsoft Store package it also sets
// CHUDWARE_STORE_PACKAGE for the worker, which then waits for the user's answer before it
// downloads anything. Call once at start, before other threads read the environment.
// `executable` is the running program: the lock file ships in its assets/.
void exposeManagedTools(const std::filesystem::path& executable);

// What the user decided about the background setup (tool_setup.py). The Microsoft Store
// version asks first: `NotAsked` until then, `Declined` after "Not now". The answer is kept
// in two marker files in `root`, setup-agreed and setup-off, which the worker watches.
enum class SetupChoice { Running, Paused, NotAsked, Declined };
SetupChoice setupChoice(const std::filesystem::path& root, bool packaged);

// Start or go on with setup (`run`), or stop it. False when the answer could not be saved.
bool chooseSetup(const std::filesystem::path& root, bool packaged, bool run);

// What to tell the user when a helper program is missing. Setup installs it on Windows, so
// nobody is asked to find it there; `elsewhere` is the text for the other platforms.
inline std::string toolNotReady([[maybe_unused]] const std::string& tool,
                                [[maybe_unused]] const std::string& elsewhere) {
#ifdef _WIN32
    return tool + " is not ready yet. Chudware can set it up for you; the status bar shows the progress or starts it.";
#else
    return elsewhere;
#endif
}

// The same for a program that `overrideVariable` can point somewhere else. When it is set, it
// is what is wrong, so the message names it.
std::string toolNotReady(const std::string& tool, const std::string& elsewhere,
                         const char* overrideVariable);

}  // namespace chudware::platform
