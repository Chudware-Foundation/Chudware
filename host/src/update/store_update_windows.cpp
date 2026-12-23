#include "store_update.h"

#if defined(_WIN32)

#include "windows_update_window.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <appmodel.h>
#include <shobjidl_core.h>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Services.Store.h>

#include <algorithm>
#include <cstdio>
#include <tuple>
#include <vector>

namespace chudware::update {
namespace {

using namespace winrt::Windows::Services::Store;
using winrt::Windows::Foundation::AsyncStatus;

std::string storeError(winrt::hresult code) {
    char text[80];
    std::snprintf(text, sizeof text, "The Microsoft Store did not answer (0x%08X)",
                  static_cast<unsigned>(code.value));
    return text;
}

// Waits with messages running, because the Store's own dialogs need them on the thread that
// asked. Returns false after `stop` asked to give up.
template <class Operation>
bool finish(const Operation& operation, const std::function<bool()>& stop = {}) {
    while (operation.Status() == AsyncStatus::Started) {
        if (stop && stop()) {
            operation.Cancel();
            return false;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    return true;
}

auto offeredUpdates(const StoreContext& store) {
    const auto operation = store.GetAppAndOptionalStorePackageUpdatesAsync();
    finish(operation);
    return operation.GetResults();
}

// services/installer/build_msix.py store_version() publishes 0.3.9 as 1.3.9.0.
std::string offeredVersion(const winrt::Windows::Foundation::Collections::IVectorView<StorePackageUpdate>& updates) {
    const auto installed = winrt::Windows::ApplicationModel::Package::Current().Id();
    const auto parts = [](const winrt::Windows::ApplicationModel::PackageVersion& v) {
        return std::make_tuple(v.Major, v.Minor, v.Build);
    };
    for (const auto& update : updates) {
        const auto id = update.Package().Id();
        const auto version = id.Version();
        // Windows does not promise that this is the new package and not the installed one.
        if (id.Name() == installed.Name() && version.Major > 0 &&
            parts(version) > parts(installed.Version()))
            return std::to_string(version.Major - 1) + "." + std::to_string(version.Minor) + "." +
                   std::to_string(version.Build);
    }
    return {};
}

bool completed(const StorePackageUpdateResult& result, std::string& error) {
    if (result.OverallState() == StorePackageUpdateState::Completed) return true;
    error = result.OverallState() == StorePackageUpdateState::Canceled
        ? "The update was cancelled"
        : "The Microsoft Store could not finish the update (state " +
              std::to_string(static_cast<int>(result.OverallState())) + ")";
    return false;
}

bool check(StoreOffer& offer, std::string& error) try {
    const auto updates = offeredUpdates(StoreContext::GetDefault());
    offer.available = updates.Size() > 0;
    if (offer.available) offer.version = offeredVersion(updates);
    return true;
} catch (const winrt::hresult_error& e) {
    error = storeError(e.code());
    return false;
}

bool download(const std::function<void(int)>& percent, const std::function<bool()>& stop,
              std::string& error) try {
    const auto store = StoreContext::GetDefault();
    const auto operation = store.TrySilentDownloadStorePackageUpdatesAsync(offeredUpdates(store));
    operation.Progress([percent](const auto&, const StorePackageUpdateStatus& status) {
        percent(static_cast<int>(std::clamp(status.PackageDownloadProgress, 0.0, 1.0) * 100));
    });
    if (!finish(operation, stop)) {
        error = "update download cancelled";
        return false;
    }
    return completed(operation.GetResults(), error);
} catch (const winrt::hresult_error& e) {
    error = storeError(e.code());
    return false;
}

// Stops the helper unless the update went through: this process then opens the app itself.
struct Reopener {
    void* process;
    bool keep = false;
    ~Reopener() {
        if (!process) return;
        if (!keep) TerminateProcess(process, 1);
        CloseHandle(process);
    }
};

bool install(const std::string& version, const std::filesystem::path& document,
             std::string& error) try {
    UpdateWindow window(std::wstring(version.begin(), version.end()));
    const auto store = StoreContext::GetDefault();
    const auto updates = offeredUpdates(store);
    if (updates.Size() == 0) {
        error = "The Microsoft Store has no update to install";
        return false;
    }
    Reopener reopener{startStoreReopener(version, document)};
    if (!reopener.process) std::fprintf(stderr, "[update] Chudware will not open by itself after the update\n");
    if (store.CanSilentlyDownloadStorePackageUpdates()) {
        const auto silent = store.TrySilentDownloadAndInstallStorePackageUpdatesAsync(updates);
        finish(silent);
        if (completed(silent.GetResults(), error)) return reopener.keep = true;
    }
    // The Store asks the user itself, in a dialog over our window.
    winrt::check_hresult(store.as<IInitializeWithWindow>()->Initialize(
        static_cast<HWND>(window.handle())));
    const auto asked = store.RequestDownloadAndInstallStorePackageUpdatesAsync(updates);
    finish(asked);
    return reopener.keep = completed(asked.GetResults(), error);
} catch (const winrt::hresult_error& e) {
    error = storeError(e.code());
    return false;
}

}  // namespace

bool installedFromStore() try {
    using namespace winrt::Windows::ApplicationModel;
    return Package::Current().SignatureKind() == PackageSignatureKind::Store;
} catch (const winrt::hresult_error&) {
    return false;  // not a package at all
}

// Windows does not open a packaged app again after an update, not even one that called
// RegisterApplicationRestart, and it ends every process of the package. So the helper runs from a
// copy outside the package, told to leave it (tested by updating a package on Windows Server 2025).
void* startStoreReopener(const std::string& version, const std::filesystem::path& document) {
    namespace fs = std::filesystem;
    wchar_t self[MAX_PATH]{}, package[PACKAGE_FULL_NAME_MAX_LENGTH + 1]{}, app[APPLICATION_USER_MODEL_ID_MAX_LENGTH]{};
    UINT32 packageSize = ARRAYSIZE(package), appSize = ARRAYSIZE(app);
    const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
    if (!length || length == MAX_PATH || GetCurrentPackageFullName(&packageSize, package) != ERROR_SUCCESS ||
        GetCurrentApplicationUserModelId(&appSize, app) != ERROR_SUCCESS)
        return nullptr;
    // removeFinishedWindowsUpdates() deletes this folder at a later launch.
    std::error_code ec;
    const fs::path name = L"chudware-update-helper.exe";
    const fs::path folder = fs::temp_directory_path(ec) /
        (L"chudware-update-store-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (ec || !fs::create_directory(folder, ec) ||
        !fs::copy_file(fs::path(self).parent_path() / name, folder / name, ec))
        return nullptr;

    std::wstring command = L"\"" + (folder / name).wstring() + L"\" --reopen-store " + app + L" " + package +
                           L" " + std::to_wstring(GetCurrentProcessId()) + L" \"" +
                           std::wstring(version.begin(), version.end()) + L"\"";
    if (!document.empty()) command += L" \"" + document.wstring() + L"\"";  // a file, so no quote or final backslash

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) return nullptr;
    DWORD policy = PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_ENABLE_PROCESS_TREE;
    PROCESS_INFORMATION process{};
    const bool started =
        UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY,
                                  &policy, sizeof policy, nullptr, nullptr) &&
        CreateProcessW((folder / name).c_str(), command.data(), nullptr, nullptr, FALSE,
                       EXTENDED_STARTUPINFO_PRESENT, nullptr, folder.c_str(), &startup.StartupInfo, &process);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    if (!started) return nullptr;
    CloseHandle(process.hThread);
    return process.hProcess;
}

StoreApi windowsStore() { return {check, download, install}; }

}  // namespace chudware::update

#endif
