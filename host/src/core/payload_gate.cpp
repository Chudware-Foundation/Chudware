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
};

// Never destroyed: the verifying thread is detached and every native exit is a hard exit.
State& state() {
    static auto* s = new State;
    return *s;
}

#ifdef _WIN32
// The window may already be on screen when the refusal comes, and a GUI launch has no
// console to read it from. require() never returns after a failure, so nothing from the
// payload starts while the dialog is open.
void explainRefusal(const std::string& why) {
    const std::string text =
        "Chudware cannot start because its installed files are damaged or incomplete.\n\n"
        "Reinstall Chudware to repair it.\n\nDetails: " + why;
    std::wstring wide(text.size() + 1, L'\0');
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(),
                                      static_cast<int>(wide.size()));
    if (n <= 0) return;
    MessageBoxW(nullptr, wide.c_str(), L"Chudware cannot start",
                MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}
#endif

}  // namespace

void arm(const std::filesystem::path& executable, bool tellUser) {
    State& s = state();
    std::lock_guard<std::mutex> lock(s.mutex);
    s.executable = executable;
    s.tellUser = tellUser;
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
    s.passedCv.wait(lock, [&s] { return !s.armed || s.passed; });
}

}  // namespace core::payload_gate
