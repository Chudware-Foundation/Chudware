#pragma once

#include <filesystem>
#include <string>

namespace chudware::update {

// Restores an interrupted Windows update before installed-payload verification.
// On non-Windows platforms this is a no-op.
bool recoverPendingWindowsUpdate(const std::filesystem::path& executable,
                                 std::string* error = nullptr);

#if defined(_WIN32)
// True while a helper is installing. The files are being replaced, so a launch must exit
// without recovering anything; the helper opens the app when it is done.
bool windowsUpdateInProgress();
// Deletes what finished updates left behind: rollback copies and helper programs.
void removeFinishedWindowsUpdates();

// Entry point for the detached chudware-update-helper.exe process.
int runWindowsUpdateHelper(int argc, wchar_t** argv);

namespace testing {
bool restoreWindowsSnapshotForTest(const std::filesystem::path& installRoot,
                                   const std::filesystem::path& rollbackRoot,
                                   const std::filesystem::path& stateFile,
                                   std::string* error = nullptr);
}
#endif

}  // namespace chudware::update
