#pragma once

#include <filesystem>
#include <memory>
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
// The open installer handle, or null when the file is not the one `sha256` names.
std::shared_ptr<void> holdInstallerForTest(const std::filesystem::path& installer,
                                           const std::string& sha256,
                                           std::filesystem::path& held);
}
#endif

}  // namespace chudware::update
