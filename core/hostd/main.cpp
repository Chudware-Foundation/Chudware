// chudware-hostd — the shared engine-host daemon.
//
// Owns the ONE libchudware instance and serves it over local IPC to every client:
// the desktop GUI, each MCP server process, and (Phase 5) supervised agent
// workers. Whichever client starts first spawns the daemon (detached, via
// chudware_ipc::spawnDetached); the daemon self-exits after CHUDWARE_HOSTD_LINGER_SECS
// of no clients + no work. See docs/reference/HOSTD.md (Phase 7).
//
//   chudware-hostd                 run (assumes already detached by the spawner)
//   chudware-hostd --foreground    same, explicit (dev convenience)
//   chudware-hostd --status        product version line (stderr) + daemon_status
//                               JSON of the running instance (stdout); a draining
//                               daemon also prints its drain reason (stderr)
//   chudware-hostd --stop          ask the running instance to drain and exit
//                               (refused while agent children run; add --force
//                               to stop them first). If the transport is dead but
//                               the recorded pid still lives, escalate: POSIX
//                               SIGTERM, wait 3s, then SIGKILL; Windows
//                               TerminateProcess (no console-ctrl route to a
//                               DETACHED_PROCESS daemon), same JSON output.
//   chudware-hostd --version       print build id + engine ABI (ONE line; parsed
//                               by the client staleness checks — see main())
//
// Startup order matters: acquire instance lock -> bind socket -> THEN load the
// engine asynchronously. Racing clients connect immediately and see state:
// "loading" in the hello instead of a connect timeout.
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cwctype>  // towlower — pidfile image-name validation in stopViaPidfile
#include <dbghelp.h>  // MiniDumpWriteDump — crash reports (installCrashReport)
#include <exception>
#include <process.h>  // _getpid
#pragma comment(lib, "dbghelp.lib")
#else
#include <unistd.h>
#include <fcntl.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <cerrno>
#include <cstring>
#endif

#include "../../services/ipc/ipc_client.h"
#include "../../services/ipc/ipc_discovery.h"
#include "../../services/ipc/ipc_transport.h"
#include "../../services/ipc/ipc_private.h"
#include "../../services/worker/cpp_core.h"
#include "autosave.h"
#include "build_info.h"
#include "hard_exit.h"
#include "hostd_log.h"
#include "server.h"
#include "tray_icon.h"
#include "util/managed_tools.h"
#include "util/platform_paths.h"  // executablePath / processAlive (one spelling per OS)
#include "security/integrity.h"
#include "worker_bridge.h"

#ifdef _WIN32
// Crash reports. A hostd spawned under Claude Code inherits SEM_NOGPFAULTERRORBOX from
// libuv, so a crash used to leave nothing: no WER event, no dump, no log line — the
// HERC rover sessions lost the daemon ~20 times in two days with hostd.log showing a
// fresh "starting" and no exit. The filter writes logs/hostd-crash-<pid>.txt (code,
// faulting module+offset, raw frames) and a minidump; the next daemon start copies the
// report into hostd.log. It runs on the crashing thread, so it allocates nothing and
// takes no lock the crash may already hold.
static wchar_t g_crashBase[MAX_PATH] = L"";  // <logs>\hostd-crash-<pid> (no extension)

static void crashWrite(HANDLE f, const char* text) {
    DWORD n = 0;
    WriteFile(f, text, (DWORD)std::strlen(text), &n, nullptr);
}

static void crashModuleOf(DWORD64 addr, char* out, size_t cap, DWORD64& base) {
    HMODULE mod = nullptr;
    base = 0;
    std::snprintf(out, cap, "?");
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) && mod) {
        char path[MAX_PATH];
        if (GetModuleFileNameA(mod, path, MAX_PATH)) {
            const char* s = std::strrchr(path, '\\');
            std::snprintf(out, cap, "%s", s ? s + 1 : path);
        }
        base = reinterpret_cast<DWORD64>(mod);
    }
}

static void crashReport(const char* what, EXCEPTION_POINTERS* ep) {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1) != 0 || !g_crashBase[0]) return;
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s.txt", g_crashBase);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char line[512];
    std::snprintf(line, sizeof line, "hostd %s crashed: %s pid=%lu thread=%lu",
                  hostd::buildId, what, GetCurrentProcessId(), GetCurrentThreadId());
    crashWrite(f, line);
    if (ep && ep->ExceptionRecord) {
        const DWORD64 at = reinterpret_cast<DWORD64>(ep->ExceptionRecord->ExceptionAddress);
        char mod[MAX_PATH];
        DWORD64 base = 0;
        crashModuleOf(at, mod, sizeof mod, base);
        std::snprintf(line, sizeof line, " code=0x%08lX at %s+0x%llX\n",
                      ep->ExceptionRecord->ExceptionCode, mod,
                      (unsigned long long)(at - base));
        crashWrite(f, line);
    } else {
        crashWrite(f, "\n");
    }
    // Raw frames (module+offset), symbolized later against the build's PDBs.
    void* frames[48];
    const USHORT n = RtlCaptureStackBackTrace(0, 48, frames, nullptr);
    for (USHORT i = 0; i < n; ++i) {
        char mod[MAX_PATH];
        DWORD64 base = 0;
        crashModuleOf(reinterpret_cast<DWORD64>(frames[i]), mod, sizeof mod, base);
        std::snprintf(line, sizeof line, "  #%02u %s+0x%llX\n", (unsigned)i, mod,
                      (unsigned long long)(reinterpret_cast<DWORD64>(frames[i]) - base));
        crashWrite(f, line);
    }
    CloseHandle(f);
    _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s.dmp", g_crashBase);
    HANDLE d = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (d != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION mei{GetCurrentThreadId(), ep, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), d,
                          MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory),
                          ep ? &mei : nullptr, nullptr, nullptr);
        CloseHandle(d);
    }
}

static LONG WINAPI crashFilter(EXCEPTION_POINTERS* ep) {
    crashReport("unhandled exception", ep);
    return EXCEPTION_CONTINUE_SEARCH;  // still let WER see it when the error mode allows
}

// Copy reports left by crashed predecessors into hostd.log once, then mark them read.
static void reportPreviousCrashes(const std::string& logDir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(logDir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("hostd-crash-", 0) != 0 || e.path().extension() != ".txt") continue;
        // Already-read reports keep the .txt extension ("x.reported.txt"); skip them, or
        // every start re-logs the same crash and appends another ".reported".
        if (name.find(".reported") != std::string::npos) continue;
        FILE* f = std::fopen(e.path().string().c_str(), "rb");
        if (!f) continue;
        char buf[2048];
        const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
        std::fclose(f);
        buf[n] = '\0';
        if (char* nl = std::strchr(buf, '\n')) *nl = '\0';
        hostd::log().line("previous daemon crash (%s): %s", name.c_str(), buf);
        fs::path seen = e.path();
        seen.replace_extension(".reported.txt");
        fs::rename(e.path(), seen, ec);
    }
}

// A daemon the GUI started has no console, so its stderr, which every worker inherits,
// went to NUL and a worker's Python traceback was lost: the log only said "child lost".
// Keep a console; anything else goes to <logs>/worker-stderr.log (previous run kept as .1).
static void captureDetachedStderr(const std::string& logDir) {
    const HANDLE current = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    if (current && current != INVALID_HANDLE_VALUE) {
        const DWORD type = GetFileType(current);
        if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE) return;  // someone collects it
        if (type == FILE_TYPE_CHAR && GetConsoleMode(current, &mode)) return;  // a console
    }
    const std::string path = logDir + "\\worker-stderr.log";
    std::error_code ec;
    if (std::filesystem::exists(std::filesystem::u8path(path), ec))
        std::filesystem::rename(std::filesystem::u8path(path),
                                std::filesystem::u8path(path + ".1"), ec);
    FILE* file = chudware_ipc::privateFile(path, true);
    if (!file) return;
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    if (handle == INVALID_HANDLE_VALUE || !SetStdHandle(STD_ERROR_HANDLE, handle)) {
        std::fclose(file);
        return;
    }
    // The CRT's stderr too, so the daemon's own diagnostics land beside its workers'.
    if (_dup2(_fileno(file), 2) == 0) setvbuf(stderr, nullptr, _IONBF, 0);
    // Never closed: it is this process's stderr until it exits.
}

static void installCrashReport(const std::string& logDir) {
    reportPreviousCrashes(logDir);
    const std::wstring dir = std::filesystem::path(logDir).wstring();
    _snwprintf_s(g_crashBase, MAX_PATH, _TRUNCATE, L"%s\\hostd-crash-%lu", dir.c_str(),
                 GetCurrentProcessId());
    SetUnhandledExceptionFilter(crashFilter);
    // Uncaught C++ exceptions and abort() never reach the SEH filter.
    std::set_terminate([] {
        crashReport("std::terminate (uncaught C++ exception)", nullptr);
        std::abort();
    });
    std::signal(SIGABRT, [](int) { crashReport("abort()", nullptr); });
}
#endif

static hostd::Server* g_server = nullptr;
// Termination requested from outside the app (SIGTERM/SIGINT, Windows console close /
// logoff / shutdown) rather than a user Quit. Unsaved docs then stay crash-recoverable:
// a session teardown, OS shutdown or GPU-reset cleanup is not the user dropping their work.
static std::atomic<bool> g_externalStop{false};
// Tray Quit under systemd arrives as a SIGTERM too; it is still a deliberate quit.
static std::atomic<bool> g_userQuit{false};

static void trayQuitThunk(void*) {
    g_userQuit.store(true);
    // When systemd supervises us (chudware-hostd.service Restart=always), a bare
    // process exit is respawned in ~2s — the tray "Quit hostd" bounce users hit.
    // systemctl --user stop is a manual stop and stays down.
    //
    // Linux-only: systemd, INVOCATION_ID and /proc/self/cgroup are all Linux. On
    // Darwin and Windows nothing supervises the daemon this way, so Quit is just
    // the in-process drain below.
    //
    // Two traps this avoids:
    //  1. INVOCATION_ID leaks into ANY process spawned from a systemd-managed
    //     desktop session (GUI-spawned dev daemons inherit it), so env presence
    //     alone mis-stops the systemd unit while the dev daemon keeps running.
    //     Verify we really ARE the unit's process via /proc/self/cgroup.
    //  2. A SYNCHRONOUS `systemctl stop` deadlocks: it waits for the unit to die,
    //     but main() can't exit until trayStop() joins the GTK thread — which is
    //     blocked inside std::system. systemd SIGKILLs after TimeoutStopSec=30
    //     (observed: "failed (Result: signal) code=killed signal=KILL"). Run it
    //     async ("&") so the GTK thread returns immediately and SIGTERM does the rest.
#if defined(__linux__)
    bool under_unit = false;
    if (const char* inv = std::getenv("INVOCATION_ID"); inv && inv[0]) {
        if (int fd = ::open("/proc/self/cgroup", O_RDONLY | O_CLOEXEC); fd >= 0) {
            char buf[4096];
            const ssize_t n = ::read(fd, buf, sizeof buf - 1);
            ::close(fd);
            if (n > 0) {
                buf[n] = 0;
                under_unit = std::string(buf, (size_t)n).find("chudware-hostd.service") !=
                             std::string::npos;
            }
        }
    }
    if (under_unit) {
        // systemctl --user needs the session bus; user services don't always get
        // DBUS_SESSION_BUS_ADDRESS. Fall back to the standard user-bus path.
        if (!std::getenv("DBUS_SESSION_BUS_ADDRESS")) {
            if (const char* xrt = std::getenv("XDG_RUNTIME_DIR"); xrt && *xrt) {
                const std::string bus = "unix:path=" + std::string(xrt) + "/bus";
                ::setenv("DBUS_SESSION_BUS_ADDRESS", bus.c_str(), /*overwrite=*/0);
            }
        }
        std::system("systemctl --user stop chudware-hostd.service >/dev/null 2>&1 &");
        // SIGTERM lands in a moment (onSignal -> stop()). Do NOT also in-process
        // stop here: a clean self-exit before the stop job registers = Restart=
        // always bounce. If the stop call somehow fails, the next Quit click retries.
        return;
    }
#endif
    if (g_server) {
        // Bounded: refuse new accepts, give current work a moment, then go regardless.
        g_server->beginDrain(/*deadlineSecs=*/5, "quit");
        g_server->stop();
    }
}

// Map server status → tray tint + tooltip. Called from a lightweight ticker
// thread so the accept loop never blocks on GTK.
static void trayStatusTick(hostd::Server* server) {
    using hostd::TrayStatus;
    const auto& st = server->status();
    const int eng = st.engineState.load();
    const int clients = st.clients.load();
    // Engine calls only — Status::inflight includes every hello/status poll and
    // permanently reads "1 in-flight" while a GUI client is connected.
    const int engInflight = server->engineInflightCount();
    const bool draining = st.draining.load();
    TrayStatus ts = TrayStatus::Idle;
    char tip[256];
    if (eng == 2) {
        ts = TrayStatus::Error;
        std::snprintf(tip, sizeof tip, "Chudware hostd — engine failed");
    } else if (draining) {
        ts = TrayStatus::Busy;
        // Bounded by CHUDWARE_HOSTD_DRAIN_GRACE_S for an explicit stop, and by the clients
        // actually working for the stale-binary self-drain — never open-ended.
        if (server->drainReason() == "stale_binary")
            std::snprintf(tip, sizeof tip,
                          "Chudware hostd — engine changed; draining (%d client%s). "
                          "Restart Chudware to load the new engine.",
                          clients, clients == 1 ? "" : "s");
        else
            std::snprintf(tip, sizeof tip, "Chudware hostd — shutting down (%d client%s)",
                          clients, clients == 1 ? "" : "s");
    } else if (eng == 0) {
        ts = TrayStatus::Busy;
        std::snprintf(tip, sizeof tip, "Chudware hostd — loading engine…");
    } else if (engInflight > 0) {
        ts = TrayStatus::Busy;
        std::snprintf(tip, sizeof tip, "Chudware hostd — %d client%s, %d in-flight",
                      clients, clients == 1 ? "" : "s", engInflight);
    } else if (clients > 0) {
        ts = TrayStatus::Idle;
        std::snprintf(tip, sizeof tip, "Chudware hostd — %d client%s (idle)",
                      clients, clients == 1 ? "" : "s");
    } else {
        ts = TrayStatus::Idle;
        std::snprintf(tip, sizeof tip, "Chudware hostd — idle (ready)");
    }
    hostd::traySetStatus(ts, tip);
}

#ifdef _WIN32

// Ctrl-C / console close / logoff / system shutdown all funnel into the same
// graceful drain the POSIX SIGTERM handler runs. Returning TRUE claims the
// event; for CTRL_CLOSE/SHUTDOWN Windows still terminates us after a grace
// period, which the final autosave fits inside.
static BOOL WINAPI onConsoleCtrl(DWORD /*ctrlType*/) {
    g_externalStop.store(true);
    if (g_server) g_server->stop();
    return TRUE;
}

static long selfPid() { return (long)_getpid(); }

#else

static void onSignal(int) {
    g_externalStop.store(true);
    if (g_server) g_server->stop();
}

static long selfPid() { return (long)::getpid(); }

#endif

// Absolute path of this daemon binary. Every client derives the instance key from
// it, so it must be the same canonical string on all three platforms —
// util/platform_paths.cpp owns the one per-OS spelling.
static std::string selfPath() { return chudware::platform::executablePath(); }

#ifndef _WIN32
// Read the PID recorded in the instance lock file (diagnostics written by
// SingleInstance::acquire). Returns 0 if unreadable / not a live process.
static long readLockPid(const std::string& lockFile) {
    if (lockFile.empty()) return 0;
    int fd = ::open(lockFile.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[64] = {0};
    const ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    if (n <= 0) return 0;
    char* end = nullptr;
    const long pid = std::strtol(buf, &end, 10);
    if (pid <= 1 || end == buf) return 0;
    // Alive?
    if (::kill((pid_t)pid, 0) != 0) return 0;
    return pid;
}

// Socket-dead fallback for --stop: the accept loop is wedged (or the sock was
// unlinked) while the process still holds the lock. Escalate via the pidfile.
// Returns 0 if the process was killed (or already gone); 1 if nothing to kill.
static int stopViaPidfile(const std::string& reason) {
    const std::string self = selfPath();
    const std::string key = chudware_ipc::instanceKey(self);
    const std::string lock = chudware_ipc::lockPath(key);
    const long pid = readLockPid(lock);
    if (pid <= 1) {
        std::fprintf(stderr,
                     "chudware-hostd: no running instance (%s); no live pid in %s\n",
                     reason.c_str(), lock.empty() ? "(no lock path)" : lock.c_str());
        return 1;
    }
    std::fprintf(stderr,
                 "chudware-hostd: socket dead (%s); escalating --stop to pid %ld via pidfile\n",
                 reason.c_str(), pid);
    if (::kill((pid_t)pid, SIGTERM) != 0) {
        if (errno == ESRCH) {
            std::printf("{\"stopped\":true,\"via\":\"pidfile\",\"pid\":%ld,"
                        "\"signal\":\"none\",\"note\":\"already gone\"}\n",
                        pid);
            return 0;
        }
        std::fprintf(stderr, "chudware-hostd: SIGTERM pid %ld failed: %s\n", pid,
                     std::strerror(errno));
        return 1;
    }
    // Wait up to 3 s for a clean exit after TERM.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!chudware::platform::processAlive(pid)) {
            std::printf("{\"stopped\":true,\"via\":\"pidfile\",\"pid\":%ld,"
                        "\"signal\":\"SIGTERM\"}\n",
                        pid);
            return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::fprintf(stderr,
                 "chudware-hostd: pid %ld still alive after SIGTERM; sending SIGKILL\n",
                 pid);
    if (::kill((pid_t)pid, SIGKILL) != 0 && errno != ESRCH) {
        std::fprintf(stderr, "chudware-hostd: SIGKILL pid %ld failed: %s\n", pid,
                     std::strerror(errno));
        return 1;
    }
    // Brief wait so callers see the process gone.
    for (int i = 0; i < 40; ++i) {
        if (!chudware::platform::processAlive(pid)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::printf("{\"stopped\":true,\"via\":\"pidfile\",\"pid\":%ld,"
                "\"signal\":\"SIGKILL\"}\n",
                pid);
    return 0;
}
#else
// The Windows singleton owns an exclusive private file handle. A separate PID
// hint supports --stop's pipe-dead escalation without opening that claimed file.
// The file is ADVISORY only: every reader re-validates the pid against a live
// chudware-hostd.exe image before touching it, so a file orphaned by a crash — or a
// pid Windows has since recycled onto an unrelated process — can never make us kill
// the wrong thing.
static std::string pidFilePath(const std::string& key) {
    const std::string dir = chudware_ipc::runtimeDir();
    if (dir.empty() || key.empty()) return "";
    return dir + "\\hostd-" + key + ".pid";
}

static void writePidFile(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (FILE* f = std::fopen(path.c_str(), "w")) {
        std::fprintf(f, "%ld\n", selfPid());
        std::fclose(f);
    }
}

static void removePidFile(const std::string& path) {
    if (!path.empty()) std::remove(path.c_str());
}

// Open the recorded process with terminate rights, but ONLY if it really is a
// chudware-hostd. nullptr = nothing live and ours behind that pid.
static HANDLE openRecordedHostd(const std::string& pidFile, long& pidOut) {
    pidOut = 0;
    if (pidFile.empty()) return nullptr;
    FILE* f = std::fopen(pidFile.c_str(), "r");
    if (!f) return nullptr;
    char buf[64] = {0};
    const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
    std::fclose(f);
    if (n == 0) return nullptr;
    char* end = nullptr;
    const long pid = std::strtol(buf, &end, 10);
    if (pid <= 1 || end == buf) return nullptr;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE,
                           FALSE, (DWORD)pid);
    if (!h) return nullptr;  // already exited, or not ours to touch
    wchar_t img[MAX_PATH];
    DWORD len = MAX_PATH;
    bool ours = QueryFullProcessImageNameW(h, 0, img, &len) && len > 0;
    if (ours) {
        std::wstring p(img, len);
        const size_t slash = p.find_last_of(L"\\/");
        std::wstring base = slash == std::wstring::npos ? p : p.substr(slash + 1);
        for (wchar_t& c : base) c = (wchar_t)std::towlower(c);
        ours = base == L"chudware-hostd.exe";
    }
    if (!ours) {
        CloseHandle(h);
        return nullptr;
    }
    pidOut = pid;
    return h;
}

// Pipe-dead fallback for --stop: mirrors the POSIX escalation above, minus its
// graceful first step. The daemon is spawned DETACHED_PROCESS (ipc_discovery_win.cpp
// spawnDetached) so it owns no console and no console-ctrl event can reach it —
// there is no Windows SIGTERM analogue to try. The graceful path IS the pipe drain
// that just failed, so escalation goes straight to TerminateProcess, the analogue of
// the POSIX SIGKILL. Same return contract (0 killed/already gone, 1 nothing to kill)
// and the same JSON shape, so callers and scripts cannot tell the platforms apart.
static int stopViaPidfile(const std::string& reason) {
    const std::string key = chudware_ipc::instanceKey(selfPath());
    const std::string pidFile = pidFilePath(key);
    long pid = 0;
    HANDLE h = openRecordedHostd(pidFile, pid);
    if (!h) {
        std::fprintf(stderr,
                     "chudware-hostd: no running instance (%s); no live pid in %s\n",
                     reason.c_str(),
                     pidFile.empty() ? "(no pidfile path)" : pidFile.c_str());
        removePidFile(pidFile);  // orphaned by a crash, or a recycled pid — sweep it
        return 1;
    }
    std::fprintf(stderr,
                 "chudware-hostd: pipe dead (%s); escalating --stop to pid %ld via pidfile\n",
                 reason.c_str(), pid);
    if (!TerminateProcess(h, 1)) {
        const DWORD e = GetLastError();
        // It raced us and exited between the image check and here.
        if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
            CloseHandle(h);
            removePidFile(pidFile);
            std::printf("{\"stopped\":true,\"via\":\"pidfile\",\"pid\":%ld,"
                        "\"signal\":\"none\",\"note\":\"already gone\"}\n",
                        pid);
            return 0;
        }
        CloseHandle(h);
        std::fprintf(stderr, "chudware-hostd: TerminateProcess pid %ld failed (%lu)\n", pid,
                     (unsigned long)e);
        return 1;
    }
    // Brief wait so callers see the process gone (the POSIX SIGKILL path waits 2 s).
    WaitForSingleObject(h, 2000);
    CloseHandle(h);
    removePidFile(pidFile);
    std::printf("{\"stopped\":true,\"via\":\"pidfile\",\"pid\":%ld,"
                "\"signal\":\"TerminateProcess\"}\n",
                pid);
    return 0;
}
#endif

// Pid of the live daemon that holds this instance, or 0. `--status` uses it to tell
// "no daemon runs" from "a daemon runs but did not answer".
static long recordedInstancePid() {
    const std::string key = chudware_ipc::instanceKey(selfPath());
#ifndef _WIN32
    return readLockPid(chudware_ipc::lockPath(key));
#else
    long pid = 0;
    HANDLE h = openRecordedHostd(pidFilePath(key), pid);
    if (!h) return 0;
    CloseHandle(h);
    return pid;
#endif
}

static std::string jsonString(const nlohmann::json& obj, const char* key) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string();
}

// --status / --stop [--force]: attach-only client against the same instance key.
// --stop falls back to the pidfile kill path when the socket/pipe is dead but the
// process still holds the lock (wedged accept loop / half-dead daemon). A draining
// daemon admits control clients (Server::admitWhileDraining), so `--status` reports
// the drain and `--stop` can turn a soft drain into a hard stop.
static int controlCommand(const char* method,
                          const nlohmann::json& params = nlohmann::json::object(),
                          bool stopEscalation = false) {
    chudware_ipc::EngineClient cli;
    chudware_ipc::EngineClient::Options opts;
    opts.hostdBin = selfPath();
    opts.clientKind = "control";
    opts.allowSpawn = false;
    std::string err;
    if (!cli.connectOrSpawn(opts, err)) {
        if (stopEscalation) return stopViaPidfile(err);
        if (const long pid = recordedInstancePid(); pid > 0) {
            // An older daemon build closes every new connect while it drains, so a live
            // pid that does not answer is not "no running instance".
            std::fprintf(stderr,
                         "chudware-hostd: daemon pid %ld is running but did not answer (%s). "
                         "It can be draining after an engine rebuild. Restart Chudware to "
                         "load the new engine.\n",
                         pid, err.c_str());
            return 1;
        }
        std::fprintf(stderr, "chudware-hostd: no running instance (%s)\n", err.c_str());
        return 1;
    }
    nlohmann::json result;
    // Bound --stop so a wedged accept loop (socket up, process frozen) cannot
    // hang the control client forever; fall through to pidfile escalation.
    const int callTimeoutMs = stopEscalation ? 2000 : -1;
    if (!cli.call(method, params, result, err, callTimeoutMs)) {
        // Connected then failed mid-call (reset / timeout) — same wedged class.
        if (stopEscalation) {
            cli.disconnect();
            return stopViaPidfile(err);
        }
        std::fprintf(stderr, "chudware-hostd: %s failed: %s\n", method, err.c_str());
        return 1;
    }
    std::printf("%s\n", result.dump(2).c_str());
    if (result.is_object() && result.value("draining", false)) {
        const auto drain = result.find("drain");
        const std::string message =
            drain != result.end() && drain->is_object() ? jsonString(*drain, "message") : "";
        std::fprintf(stderr, "chudware-hostd: daemon pid %ld is draining (%s). %s\n",
                     result.value("pid", 0L), jsonString(result, "drain_reason").c_str(),
                     message.c_str());
    }
    return 0;
}

// Bound the whole shutdown. Once the accept loop stops, no client can connect, yet the
// singleton lock stays held until the process exits: every client meanwhile reports
// "hostd rendezvous broken" and no replacement daemon can start. The work left after
// that point (in-flight engine calls, the final autosave, engine teardown) has no bound
// of its own, and on 2026-12-02 an idle-exit's final autosave sat 45+ min in OCCT's STEP
// writer, blocking every agent until the user killed the daemon. Past the deadline, exit
// hard: the earlier periodic snapshots in this session's autosave dir are migrated for
// recovery by the next daemon's start (Autosave::recoverPriorSession).
static void armShutdownDeadline(const std::string& pidFile) {
    int budgetSecs = 60;
    if (const char* b = std::getenv("CHUDWARE_HOSTD_SHUTDOWN_BUDGET_S"); b && *b)
        budgetSecs = std::max(1, std::atoi(b));
    std::thread([budgetSecs, pidFile] {
        std::this_thread::sleep_for(std::chrono::seconds(budgetSecs));
        hostd::log().line("shutdown still running after %ds (an engine call, the final "
                          "autosave or engine teardown is stuck) — exiting hard; unsaved "
                          "work recovers from the last autosave snapshots on next start",
                          budgetSecs);
#ifdef _WIN32
        removePidFile(pidFile);
#else
        (void)pidFile;
#endif
        hostd::hardExit(3);
    }).detach();
}

#ifdef _WIN32
// The engine load that overlaps the payload check. Joined on every way out of main, including
// a failed check and a lost start race.
struct EnginePreload {
    std::thread thread;
    std::string err;
    void start() {
        thread = std::thread([this] { core::cpp_core().ensureLoaded(err); });
    }
    // Waits for a started load; "" when it succeeded or never started.
    std::string finish() {
        if (thread.joinable()) thread.join();
        return err;
    }
    ~EnginePreload() { finish(); }
};
#endif

int main(int argc, char** argv) {
    // Argv dispatch comes BEFORE payload verification, deliberately. The control
    // verbs below either print a compile-time constant or talk to an already-running
    // daemon over the control socket; none of them dlopens a byte of the signed
    // payload, so hashing ~800 MB of it first bought nothing and cost ~2.7 s EACH.
    // That was not a one-off: services/ipc/ipc_client.cpp diskBuildId() execs
    // `chudware-hostd --version` on every connect to compare build ids, so a single
    // GUI launch paid this toll repeatedly before the tray icon could appear.
    // The gate that matters guards the daemon path below — the one that loads
    // libchudware — and it still runs unconditionally there.
    std::string mode = argc > 1 ? argv[1] : "";
    const bool cell = mode == "--cell";
    int gatewayFd = -1;
    std::string cellState, cellWork;
    if (cell) {
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
        std::fprintf(stderr, "chudware-hostd: tenant cells require POSIX socket activation\n");
        return 2;
#else
        for (int i = 2; i < argc; ++i) {
            const std::string option = argv[i];
            if (i + 1 == argc) return 2;
            const std::string value = argv[++i];
            if (option == "--gateway-listen-fd") {
                char* end = nullptr;
                const long fd = std::strtol(value.c_str(), &end, 10);
                if (!end || *end || fd < 3 || fd > 2147483647) return 2;
                gatewayFd = static_cast<int>(fd);
            } else if (option == "--cell-state") cellState = value;
            else if (option == "--cell-work") cellWork = value;
            else return 2;
        }
        if (gatewayFd < 3 || !std::filesystem::path(cellState).is_absolute() ||
            !std::filesystem::path(cellWork).is_absolute() ||
            !std::filesystem::is_directory(cellWork) || !chudware_ipc::privateDir(cellState)) {
            std::fprintf(stderr, "chudware-hostd: cell requires gateway fd and absolute state/work directories\n");
            return 2;
        }
        // Trusted launch configuration, established before engine loading or requests.
        if (::setenv("CHUDWARE_NATIVE_ROOT", cellWork.c_str(), 1) != 0 ||
            ::setenv("CHUDWARE_CELL_STATE", cellState.c_str(), 1) != 0) return 1;
#endif
    }
    if (mode == "--version") {
        // ONE line, "chudware-hostd <build-id>", and it must stay that way: two
        // independent staleness checks parse this output and disagree about where
        // to look. services/ipc/ipc_client.cpp diskBuildId() fgets() only the FIRST
        // line and takes its last token; services/mcp/daemon_bridge.py
        // _disk_build_id() takes the last token of the WHOLE output. A second line
        // satisfies neither pair — it makes one of them compare a fragment of the
        // product version against hello.git_rev and declare every daemon stale.
        // The product version has its own surfaces: `--status` (below), the GUI's
        // `chudware --version`, and the About modal.
        std::printf("chudware-hostd %s\n", hostd::buildId);
        return 0;
    }
    if (mode == "--status") {
        // Banner on stderr, JSON on stdout: `--status` is documented to emit one
        // parseable JSON document (docs/reference/PACKAGING_WINDOWS.md), so the
        // version cannot go in front of it on stdout. In a terminal both stream to
        // the same place; redirected, the JSON stays clean. This is THIS binary's
        // version; the running daemon's own identity is `git_rev` in the payload,
        // and the two differing is exactly the stale-daemon case worth seeing.
        std::fprintf(stderr, "chudware %s\n", hostd::versionLine);
        return controlCommand("daemon_status");
    }
    if (mode == "--stop") {
        // Bare --stop is refused while agent children run (mission_active);
        // --stop --force stops the children (TERM -> grace -> KILL) first.
        // Socket-dead + live pidfile: escalate to SIGTERM / SIGKILL.
        const bool force = argc > 2 && std::string(argv[2]) == "--force";
        return controlCommand("daemon_drain", {{"force", force}},
                              /*stopEscalation=*/true);
    }
    if (!mode.empty() && mode != "--foreground" && !cell) {
        std::fprintf(stderr,
                     "usage: chudware-hostd [--foreground|--status|--stop [--force]|--version]\n"
                     "       chudware-hostd --cell --gateway-listen-fd N --cell-state DIR --cell-work DIR\n");
        return 2;
    }

#if defined(__linux__) && defined(__GLIBC__)
    // Each thread that worked on geometry keeps the free end of its own heap, which even
    // malloc_trim leaves alone. By default glibc raises the size it keeps to as much as
    // 64 MB a thread, so an engine with a dozen of them held hundreds of MB for nothing.
    // No effect with tcmalloc, which released daemons link (tcmalloc_trim.cpp).
    ::mallopt(M_TRIM_THRESHOLD, 2 * 1024 * 1024);
    ::mallopt(M_MMAP_THRESHOLD, 4 * 1024 * 1024);
#endif

    const std::filesystem::path executable = selfPath();
    if (!cell) chudware::platform::usePrivateTempFolder();  // a cell has its own
    // Before the engine loads, which may read these.
    if (!cell) chudware::platform::exposeManagedTools(executable);
    // Every package installs hostd beside the GUI, whose assets/ carries the materials
    // registry and the CAM starter library. Without this the engine only knows the build
    // machine's source paths, and on an installed copy every material falls back to the
    // steel default and the machining library is empty.
    static const char* const kBundledSeeds[][2] = {
        {"CHUDWARE_BUNDLED_MATERIALS_REGISTRY", "materials/registry.json"},
        {"CHUDWARE_BUNDLED_CAM_LIBRARY", "cam/library.json"}};
    for (const auto& seed_file : kBundledSeeds) {
        const char* name = seed_file[0];
        if (const char* seed = std::getenv(name); seed && seed[0]) continue;
        const std::filesystem::path file = executable.parent_path() / "assets" / seed_file[1];
        std::error_code ec;
        if (std::filesystem::is_regular_file(file, ec)) {
#ifdef _WIN32
            ::_wputenv_s(std::filesystem::u8path(name).wstring().c_str(), file.wstring().c_str());
#else
            ::setenv(name, file.c_str(), 1);
#endif
        }
    }

#ifdef _WIN32
    // Pinned: every worker/agent spawn re-checks the payload (ProtectedOperation), and
    // without pins each check re-hashed ~1 GB the startup check had just verified.
    // The engine and its libraries are checked first and then load while the rest of the
    // payload (the Python packages and CEF, most of the bytes) is hashed. Nothing listens or
    // serves before the whole payload has passed.
    EnginePreload preload;
    const auto integrity =
        chudware::security::verifyInstalledPayloadPinned(executable, [&] { preload.start(); });
#else
    const auto integrity = chudware::security::verifyInstalledPayload(
        executable, chudware::security::VerifyMode::Startup);
#endif
    if (!integrity.ok) {
        std::fprintf(stderr, "chudware-hostd: installed payload integrity failed (%s): %s\n",
                     chudware::security::integrityReasonName(integrity.reason),
                     integrity.detail.c_str());
        return chudware::security::kIntegrityFailureExitCode;
    }

    const std::string self = selfPath();
    const std::string state = cell ? cellState : chudware_ipc::stateDir();
    if (state.empty()) {
        std::fprintf(stderr, "chudware-hostd: no owner-private state directory\n");
        return 1;
    }
    const std::string key = cell ? "cell" : chudware_ipc::instanceKey(self);
    const std::string lock = cell ? state + "/hostd.lock" : chudware_ipc::lockPath(key);
    const std::string sock = cell ? state + "/gateway-inherited" : chudware_ipc::socketPath(key);
    if (lock.empty() || sock.empty()) {
        std::fprintf(stderr, "chudware-hostd: no usable runtime dir\n");
        return 1;
    }

#ifndef _WIN32
    hostd::log().open(state + "/logs");
#endif

    // 1. Single instance. Losing the race is SUCCESS for a spawn-on-demand
    //    daemon: the winner serves everyone; exit 0 so the spawner's retry
    //    loop lands on it.
    chudware_ipc::SingleInstance instance;
    std::string err;
    if (!instance.acquire(lock, err)) {
        if (cell) {
            std::fprintf(stderr, "chudware-hostd: cell lock unavailable: %s\n", err.c_str());
            return 1;
        }
        // Spawn-loser flock-wait. The incumbent may be mid-drain with
        // the sock still up (or briefly gone). Poll for either a live sock
        // (client will reconnect) or a freed lock we can claim — up to ~5 s —
        // instead of immediately exiting and leaving the spawner to burn budget.
        hostd::log().line("spawn race lost (%s) — waiting for incumbent", err.c_str());
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < deadline) {
            std::string cerr;
            chudware_ipc::IpcConn probe = chudware_ipc::connectTo(sock, cerr);
            if (probe.valid()) {
                hostd::log().line("incumbent reachable — exiting 0 for client reconnect");
                return 0;
            }
            if (instance.acquire(lock, err)) {
                hostd::log().line("lock freed — becoming the daemon");
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!instance.held()) {
            hostd::log().line("spawn race still lost after wait — exiting 0");
            return 0;
        }
    }

#ifdef _WIN32
    // The private logs allow only one writer. A concurrent starter can lose the
    // singleton race while holding the log, leaving the running daemon silent.
    hostd::log().open(state + "/logs");
    captureDetachedStderr(state + "/logs");
    installCrashReport(state + "/logs");
#else
    // 1b. Housekeeping: sweep dead sibling endpoints. SIGKILLed daemons (mostly
    // scratch pytest instances) leave hostd-*.sock/.lock pairs behind forever —
    // the flock died with the process, so a non-blocking acquire tells us the
    // owner is gone and the pair is garbage. Own key is skipped (we hold it).
    if (!cell) {
        namespace fs = std::filesystem;
        const std::string dir = fs::path(sock).parent_path().string();
        std::error_code ec;
        int swept = 0;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            const std::string name = e.path().filename().string();
            if (name.rfind("hostd-", 0) != 0 || e.path().extension() != ".lock") continue;
            if (e.path().string() == lock) continue;
            chudware_ipc::SingleInstance probe;
            std::string perr;
            if (!probe.acquire(e.path().string(), perr)) continue;  // owner alive
            fs::remove(e.path(), ec);
            fs::path s = e.path();
            s.replace_extension(".sock");
            if (fs::remove(s, ec)) ++swept;
        }
        if (swept) hostd::log().line("swept %d dead sibling endpoint(s) in %s", swept, dir.c_str());
    }
#endif

#ifdef _WIN32
    // 1b (Windows). We now hold the exclusive instance lock file, so record our pid for --stop's
    // pipe-dead escalation (stopViaPidfile). Only the winner writes it, so the file
    // always names the daemon that actually holds the name. No stale-file sweep is
    // needed here: the reader validates the pid against a live chudware-hostd.exe
    // image and deletes the file when it does not resolve.
    const std::string pidFile = pidFilePath(key);
    writePidFile(pidFile);
#endif

    // 2. Bind before engine load.
    chudware_ipc::IpcListener listener;
    if (!(cell ? listener.adoptListeningFd(gatewayFd, err) : listener.listen(sock, err))) {
        hostd::log().line("listen failed: %s", err.c_str());
        std::fprintf(stderr, "chudware-hostd: %s\n", err.c_str());
        return 1;
    }

    std::random_device random;
    const std::string daemonStartId =
        std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()) + "-" +
        std::to_string(selfPid()) + "-" + std::to_string(random()) + "-" +
        std::to_string(random());
    hostd::Server server(std::move(listener), hostd::buildId, daemonStartId);
    if (cell) {
        std::string policy = "/opt/chudware/contracts/cell_methods.json";
#ifdef CHUDWARE_DEVELOPER_BUILD
        if (const char* overridePath = std::getenv("CHUDWARE_CELL_METHODS_FILE");
            overridePath && *overridePath) policy = overridePath;
#endif
        if (!server.configureCell(cellState, cellWork, policy, err)) {
            std::fprintf(stderr, "chudware-hostd: cell configuration failed: %s\n", err.c_str());
            return 1;
        }
    }
    server.children().setLogDir(state + "/logs");
    if (!cell) hostd::WorkerBridge::setDaemonIdentity(self, key);
    server.setSelfBinary(self);  // stale-binary self-drain watches this + libchudware
    g_server = &server;
#ifdef _WIN32
    SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
    // No SIGPIPE on Windows: a dead client mid-write surfaces as a WriteFile
    // error (ERROR_BROKEN_PIPE), which IpcConn::writeLine already handles.
#else
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);
    std::signal(SIGPIPE, SIG_IGN);  // dead client mid-write must not kill the daemon
#endif

    hostd::log().line("hostd %s starting: key=%s sock=%s pid=%ld", hostd::buildId,
                      key.c_str(), sock.c_str(), selfPid());

    // Optional system tray (Windows notification area, Linux + libappindicator). No-op
    // when disabled, headless, or the feature was not compiled in.
    hostd::trayStart(self);
    hostd::traySetQuitHandler(&trayQuitThunk, nullptr);
    hostd::traySetStatus(hostd::TrayStatus::Busy, "Chudware hostd — starting…");
    std::atomic<bool> trayTickerStop{false};
    std::thread trayTicker([&server, &trayTickerStop] {
        while (!trayTickerStop.load()) {
            trayStatusTick(&server);
            for (int i = 0; i < 10 && !trayTickerStop.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });

    // 3. Load the engine asynchronously (many seconds for OCCT).
    std::thread loader([&] {
        std::string lerr;
#ifdef _WIN32
        lerr = preload.finish();
#endif
        if (lerr.empty() && core::cpp_core().ensureLoaded(lerr)) {
            if (!server.installCacheRefreshSink()) {
                if (cell) {
                    server.status().engineErr = "cell engine lacks cache refresh publication export";
                    server.status().engineState = 2;
                    hostd::log().line("%s", server.status().engineErr.c_str());
                    server.stop();
                    return;
                }
                hostd::log().line("engine has no asynchronous cache refresh publication export");
            }
            server.status().engineState = 1;
            hostd::log().line("engine loaded, abi=%s",
                              core::cpp_core().abiVersion().c_str());
        } else {
            server.status().engineErr = lerr;
            server.status().engineState = 2;
            hostd::log().line("engine load FAILED: %s", lerr.c_str());
        }
    });

    // 4. Autosave scheduler + prior-session recovery (Phase 3). Keyed by
    //    instance so scratch/test daemons never touch the real one's sessions.
    hostd::Autosave autosave;
    if (!chudware_ipc::privateDir(state + "/hostd_autosave")) {
        hostd::log().line("cannot secure autosave directory");
        trayTickerStop.store(true);
        if (trayTicker.joinable()) trayTicker.join();
        hostd::trayStop();
        loader.join();
        return 1;
    }
    server.setAutosave(&autosave);
    if (!autosave.start(state + "/hostd_autosave/" + key, &server.status().engineState)) {
        trayTickerStop.store(true);
        if (trayTicker.joinable()) trayTicker.join();
        hostd::trayStop();
        loader.join();
        return 1;
    }

    int linger = 120;
    if (const char* l = std::getenv("CHUDWARE_HOSTD_LINGER_SECS"); l && *l)
        linger = std::max(1, std::atoi(l));
    // Short idle grace once the last GUI has detached (and no MCP client or
    // in-flight agent work pins the daemon) — the daemon should not outlive
    // the GUI on its own.
    int guiExitGrace = 10;
    if (const char* g = std::getenv("CHUDWARE_HOSTD_GUI_EXIT_GRACE_S"); g && *g)
        guiExitGrace = std::max(1, std::atoi(g));
    server.setGuiExitGrace(guiExitGrace);
    if (const char* a = std::getenv("CHUDWARE_HOSTD_AGENT_PAUSE_GRACE_S"); a && *a)
        server.setAgentPauseGrace(std::atoi(a));
#ifdef _WIN32
    server.setOnStopAccepting([pidFile] { armShutdownDeadline(pidFile); });
#else
    server.setOnStopAccepting([] { armShutdownDeadline(std::string()); });
#endif
    server.run(linger);

    trayTickerStop.store(true);
    if (trayTicker.joinable()) trayTicker.join();
    hostd::trayStop();

    // Every exit preserves outstanding work; external termination is not a discard.
    autosave.stop(/*keepForRecovery=*/g_externalStop.load() && !g_userQuit.load());
    loader.join();
    // Deterministically reap the directly-owned worker child on explicit drain/--stop
    // (or ordinary idle-exit), rather than relying on static-destructor order.
    hostd::WorkerBridge::shutdownIfCreated();
    // Autosave may itself start verification. Join after its final snapshot and
    // before the engine's function-local statics or OCCT registries are torn down.
    if (!core::cpp_core().drainBackgroundTasks())
        hostd::log().line("engine background task drain unavailable or failed");
    // Drain window: hand the sock path to SingleInstance BEFORE the
    // Server dtor closes the listen fd, so unlink happens only at flock release
    // (instance is destroyed after server, so order is: close fd → release flock
    // → unlink sock). Clients never observe lock-held-with-no-sock.
    instance.setSockPathToUnlink(server.detachSocketForFlockRelease());
#ifdef _WIN32
    // Clean exit: drop our pid record so a later --stop reports "no running
    // instance" instead of doing an OpenProcess probe on a dead pid.
    removePidFile(pidFile);
#endif
    const int code = cell && server.status().engineState == 2 ? 1 : 0;
    // A rebuild or snapshot that was given up may still be running. Nothing waits for it, but
    // the engine cannot be taken down around it.
    nlohmann::json progress;
    std::string progressErr;
    const bool leftBehind = autosave.captureHung() ||
        (server.status().engineState == 1 &&
         core::cpp_core().call("prof_compile_progress", nlohmann::json::object(), progress,
                               progressErr) &&
         progress.is_object() && progress.value("abandoned", 0) > 0);
    hostd::log().line("hostd exiting%s", leftBehind ? " (an abandoned rebuild was still running)" : "");
    if (leftBehind) hostd::hardExit(code);
    return code;
}
