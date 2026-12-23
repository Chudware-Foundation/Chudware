#include "core/payload_gate.h"

#include "core/startup_trace.h"
#include "security/integrity.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include "platform/desktop_launch.h"
#include "platform/message_window.h"
#include "ui/anim.h"

#include <chrono>
#endif

namespace core::payload_gate {
namespace {

struct State {
    std::mutex mutex;
    std::condition_variable passedCv;
    std::filesystem::path executable;
    bool tellUser = false;
    bool armed = false;
    bool started = false;
    bool passed = false;
    std::thread::id mainThread;
    std::string refusal;  // Linux: what the main thread is to show before it ends the process
    bool refusalTaken = false;
};

// Never destroyed: the verifying thread is detached and every native exit is a hard exit.
State& state() {
    static auto* s = new State;
    return *s;
}

#if defined(_WIN32) || defined(__linux__)
std::string refusalText(const char* repair, const std::string& why) {
    return std::string("Chudware cannot start because its installed files are damaged or incomplete.\n\n") +
           repair + "\n\nDetails: " + why;
}
#endif

#ifdef _WIN32
// The window may already be on screen when the refusal comes, and a GUI launch has no
// console to read it from. require() never returns after a failure, so nothing from the
// payload starts while the dialog is open.
void explainRefusal(const std::string& why) {
    const std::string text = refusalText("Reinstall Chudware to repair it.", why);
    std::wstring wide(text.size() + 1, L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(),
                                      static_cast<int>(wide.size()));
    if (n <= 0) return;
    MessageBoxW(nullptr, wide.c_str(), L"Chudware cannot start",
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}
#elif defined(__linux__)
// A launch from the menu has no terminal, and a window belongs to the main thread. That one
// takes the text in its next frame, or in require(). Returns when it is too busy to.
void explainRefusal(State& s, const std::string& why) {
    std::unique_lock<std::mutex> lock(s.mutex);
    const std::string executable = s.executable.string();
    const bool appImage = platform::guiInstallPath(executable) != executable;
    s.refusal = refusalText(appImage ? "Download the AppImage again to repair it."
                                     : "Reinstall the Chudware package to repair it.", why);
    lock.unlock();
    s.passedCv.notify_all();
    ui::anim::wakeLoop();
    lock.lock();
    if (s.passedCv.wait_for(lock, std::chrono::seconds(10), [&s] { return s.refusalTaken; }))
        s.passedCv.wait(lock, [] { return false; });  // the main thread ends the process
}
#endif

}  // namespace

void arm(const std::filesystem::path& executable, bool tellUser) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.executable = executable;
    s.tellUser = tellUser;
    s.mainThread = std::this_thread::get_id();
    s.armed = true;
}

void start() {
    State& s = state();
    std::filesystem::path executable;
    bool tellUser = false;
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.armed || s.started) return;
        s.started = true;
        executable = s.executable;
        tellUser = s.tellUser;
    }
    std::thread([executable, tellUser, &s] {
#ifdef _WIN32
        // Pinned, as hostd's own check is: each local worker spawn re-checks the payload
        // (ProtectedOperation in services/worker/worker_client.cpp), and without pins every
        // one re-hashed the sidecars' libraries and programs this check had just verified.
        const auto verified = chudware::security::verifyInstalledPayloadPinned(executable);
#else
        const auto verified = chudware::security::verifyInstalledPayload(
            executable, chudware::security::VerifyMode::Startup);
#endif
        if (!verified.ok) {
            std::fprintf(stderr, "chudware: installed payload integrity failed (%s): %s\n",
                         chudware::security::integrityReasonName(verified.reason),
                         verified.detail.c_str());
            std::fflush(nullptr);
#ifdef _WIN32
            if (tellUser)
                explainRefusal(std::string(chudware::security::integrityReasonName(
                                   verified.reason)) + ": " + verified.detail);
#elif defined(__linux__)
            if (tellUser)
                explainRefusal(s, std::string(chudware::security::integrityReasonName(
                                      verified.reason)) + ": " + verified.detail);
#else
            (void)tellUser;
#endif
            std::_Exit(chudware::security::kIntegrityFailureExitCode);
        }
        startup_trace::mark("payload verified");
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.passed = true;
        }
        s.passedCv.notify_all();
    }).detach();
}

void passVerifiedByDaemon() {
    State& s = state();
    {
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.armed || s.started) return;
        s.started = true;
        s.passed = true;
    }
    startup_trace::mark("payload verified by the daemon this launch started");
    s.passedCv.notify_all();
}

void require() {
    start();
    State& s = state();
    std::unique_lock<std::mutex> lock(s.mutex);
    const bool main = std::this_thread::get_id() == s.mainThread;
    s.passedCv.wait(lock, [&s, main] {
        return !s.armed || s.passed || (main && !s.refusal.empty());
    });
    lock.unlock();
    showRefusal();
}

void showRefusal() {
#ifdef __linux__
    State& s = state();
    std::unique_lock<std::mutex> lock(s.mutex);
    if (s.refusal.empty() || std::this_thread::get_id() != s.mainThread) return;
    s.refusalTaken = true;
    const std::string text = s.refusal;
    lock.unlock();
    s.passedCv.notify_all();
    platform::showMessageWindow("Chudware cannot start", text);
    std::_Exit(chudware::security::kIntegrityFailureExitCode);
#endif
}

}  // namespace core::payload_gate
