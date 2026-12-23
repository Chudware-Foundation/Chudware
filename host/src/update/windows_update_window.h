#pragma once

#if defined(_WIN32)

#include <atomic>
#include <string>
#include <thread>

namespace chudware::update {

// The one thing on screen while an update installs: a small Chudware window with a moving
// bar, on its own thread, from the moment the app closes until it opens again. Setup itself
// runs hidden. Drawn with GDI because the helper runs alone from a temporary directory.
class UpdateWindow {
public:
    explicit UpdateWindow(std::wstring version);  // the version may be empty
    ~UpdateWindow();
    UpdateWindow(const UpdateWindow&) = delete;
    UpdateWindow& operator=(const UpdateWindow&) = delete;
    // The HWND, for a dialog that needs an owner. Null while there is no window.
    void* handle() const { return window_; }

private:
    void* closeEvent_ = nullptr;
    std::atomic<void*> window_{nullptr};
    std::thread thread_;
};

}  // namespace chudware::update

#endif
