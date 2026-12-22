#include "store_update.h"

#if defined(_WIN32)

#include "windows_update_window.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl_core.h>

#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Services.Store.h>

#include <algorithm>
#include <cstdio>
#include <tuple>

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

// Windows only opens an app again that ran for a minute, to stop restart loops.
void waitUntilRestartable() {
    FILETIME created{}, unused{}, now{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &unused, &unused, &unused)) return;
    GetSystemTimeAsFileTime(&now);
    const auto milliseconds = [](const FILETIME& t) {
        return ((static_cast<ULONGLONG>(t.dwHighDateTime) << 32) | t.dwLowDateTime) / 10000;
    };
    const ULONGLONG age = milliseconds(now) - std::min(milliseconds(now), milliseconds(created));
    if (age < 62000) Sleep(static_cast<DWORD>(62000 - age));
}

bool install(const std::string& version, const std::filesystem::path& document,
             std::string& error) try {
    UpdateWindow window(std::wstring(version.begin(), version.end()));
    waitUntilRestartable();
    registerRestartAfterUpdate(document);
    const auto store = StoreContext::GetDefault();
    const auto updates = offeredUpdates(store);
    if (updates.Size() == 0) {
        error = "The Microsoft Store has no update to install";
        return false;
    }
    if (store.CanSilentlyDownloadStorePackageUpdates()) {
        const auto silent = store.TrySilentDownloadAndInstallStorePackageUpdatesAsync(updates);
        finish(silent);
        if (completed(silent.GetResults(), error)) return true;
    }
    // The Store asks the user itself, in a dialog over our window.
    winrt::check_hresult(store.as<IInitializeWithWindow>()->Initialize(
        static_cast<HWND>(window.handle())));
    const auto asked = store.RequestDownloadAndInstallStorePackageUpdatesAsync(updates);
    finish(asked);
    return completed(asked.GetResults(), error);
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

bool registerRestartAfterUpdate(const std::filesystem::path& document) {
    std::wstring arguments = document.empty() ? L"" : L"\"" + document.wstring() + L"\"";
    if (arguments.size() >= RESTART_MAX_CMD_LINE) arguments.clear();
    return SUCCEEDED(RegisterApplicationRestart(
        arguments.c_str(), RESTART_NO_CRASH | RESTART_NO_HANG | RESTART_NO_REBOOT));
}

StoreApi windowsStore() { return {check, download, install}; }

}  // namespace chudware::update

#endif
