// Windows only: start a Chudware helper so it keeps the Microsoft Store package's view of
// the user's files.
//
// A packaged app's AppData is redirected into its package folder. By default a child whose
// program lies outside the package, such as the payload the Python sidecars unpack into
// AppData, runs without the package and sees the real AppData: the sidecar then cannot find
// the DLLs unpacked beside it. This policy keeps the child and everything it starts inside.
// An app without package identity is unaffected.
#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <vector>

namespace chudware::platform {

// Fill in get()'s other fields, then pass get() and flags() to CreateProcessW.
class PackagedStartupInfo {
public:
    PackagedStartupInfo() {
        info_.StartupInfo.cb = sizeof info_.StartupInfo;
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        storage_.resize(size);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!size || !InitializeProcThreadAttributeList(list, 1, 0, &size)) return;
        info_.lpAttributeList = list;
        info_.StartupInfo.cb = sizeof info_;
        UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY, &policy_,
                                  sizeof policy_, nullptr, nullptr);
    }
    ~PackagedStartupInfo() {
        if (info_.lpAttributeList) DeleteProcThreadAttributeList(info_.lpAttributeList);
    }
    PackagedStartupInfo(const PackagedStartupInfo&) = delete;
    PackagedStartupInfo& operator=(const PackagedStartupInfo&) = delete;

    STARTUPINFOW* get() { return &info_.StartupInfo; }
    DWORD flags() const { return info_.lpAttributeList ? EXTENDED_STARTUPINFO_PRESENT : 0; }

private:
    STARTUPINFOEXW info_{};
    DWORD policy_ = PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_DISABLE_PROCESS_TREE;
    std::vector<unsigned char> storage_;
};

}  // namespace chudware::platform
#endif  // _WIN32
