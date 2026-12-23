// The in-app browser's child processes must really be sandboxed. Starts the browser the way
// the app does, runs a page with script in it, and asks the operating system what the child
// processes may do. CEF's own settings are not evidence: a child can start without its
// sandbox while the setting says it is on.
//
// With --blocked it plays security software that ends those processes right after their start:
// this process, which in the app holds the user's documents, must live on.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include <tlhelp32.h>
#include <winternl.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

#include "ui/widgets/cef/cef_app.h"
#include "ui/widgets/cef/cef_headless.h"

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

struct Child {
    std::string type;          // Chromium's --type: renderer, gpu-process, utility
    std::string command_line;
    std::string facts;         // for the log
    bool sandboxed = false;
    int pid = 0;
};

std::string process_type(const std::string& command_line) {
    const std::string flag = "--type=";
    const auto at = command_line.find(flag);
    if (at == std::string::npos) return {};
    const auto from = at + flag.size();
    return command_line.substr(from, command_line.find_first_of(" \"", from) - from);
}

#ifdef _WIN32

std::string command_line_of(HANDLE process) {
    using Query = NTSTATUS(NTAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<Query>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
    std::vector<char> buffer(64 * 1024);
    constexpr int kProcessCommandLineInformation = 60;
    if (!query || query(process, kProcessCommandLineInformation, buffer.data(),
                        static_cast<ULONG>(buffer.size()), nullptr) < 0)
        return {};
    const auto* text = reinterpret_cast<const UNICODE_STRING*>(buffer.data());
    std::string out;
    for (USHORT i = 0; i < text->Length / sizeof(wchar_t); ++i)
        out += static_cast<char>(text->Buffer[i] < 128 ? text->Buffer[i] : '?');
    return out;
}

std::vector<Child> children() {
    std::vector<Child> out;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ParentProcessID != GetCurrentProcessId()) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) continue;
        Child child;
        child.pid = static_cast<int>(entry.th32ProcessID);
        child.command_line = command_line_of(process);
        child.type = process_type(child.command_line);
        HANDLE token = nullptr;
        if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
            alignas(TOKEN_MANDATORY_LABEL) char label[128];
            DWORD size = 0;
            DWORD integrity = SECURITY_MANDATORY_SYSTEM_RID;
            if (GetTokenInformation(token, TokenIntegrityLevel, label, sizeof label, &size)) {
                PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
                integrity = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1u);
            }
            const bool restricted = IsTokenRestricted(token) != FALSE;
            child.sandboxed = integrity <= SECURITY_MANDATORY_LOW_RID && restricted;
            char facts[96];
            std::snprintf(facts, sizeof facts, "integrity 0x%04lX, %s token", integrity,
                          restricted ? "restricted" : "unrestricted");
            child.facts = facts;
            CloseHandle(token);
        } else {
            child.facts = "token unreadable, error " + std::to_string(GetLastError());
        }
        CloseHandle(process);
        if (!child.type.empty()) out.push_back(std::move(child));
    }
    CloseHandle(snapshot);
    return out;
}

#else

// Empty when the process ends between opening and reading its file: an istreambuf_iterator
// would throw there and end this program.
std::string read_all(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

std::string status_field(const std::string& status, const std::string& name) {
    const auto at = status.find("\n" + name + ":");
    if (at == std::string::npos) return {};
    const auto from = status.find_first_not_of(" \t", at + name.size() + 2);
    return status.substr(from, status.find('\n', from) - from);
}

// Every descendant: renderers are children of Chromium's zygote process, not ours.
std::vector<Child> children() {
    struct Process { int parent; std::string status; };
    std::map<int, Process> all;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator("/proc", ec)) {
        const int pid = std::atoi(entry.path().filename().c_str());
        if (pid <= 0) continue;
        std::string status = read_all(entry.path() / "status");
        const int parent = std::atoi(status_field(status, "PPid").c_str());
        all[pid] = {parent, std::move(status)};
    }
    std::vector<Child> out;
    for (const auto& [pid, process] : all) {
        int ancestor = process.parent;
        while (ancestor > 1 && ancestor != ::getpid() && all.count(ancestor))
            ancestor = all[ancestor].parent;
        if (ancestor != ::getpid()) continue;
        Child child;
        child.pid = pid;
        child.command_line = read_all("/proc/" + std::to_string(pid) + "/cmdline");
        for (char& c : child.command_line)
            if (c == '\0') c = ' ';
        child.type = process_type(child.command_line);
        const std::string seccomp = status_field(process.status, "Seccomp");
        // More than one id: the process lives in a process namespace of its own.
        const std::string ids = status_field(process.status, "NSpid");
        const bool own_namespace = ids.find_first_of(" \t") != std::string::npos;
        child.sandboxed = seccomp == "2" && own_namespace;
        child.facts = "seccomp " + seccomp + (own_namespace ? ", own" : ", shared") + " process namespace";
        if (!child.type.empty()) out.push_back(std::move(child));
    }
    return out;
}

#endif

void end_process(int pid) {
#ifdef _WIN32
    if (HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid))) {
        TerminateProcess(process, 1);
        CloseHandle(process);
    }
#else
    ::kill(pid, SIGKILL);
#endif
}

void run_blocked() {
    std::atomic<bool> done{false};
    std::atomic<int> graphics{0}, pages{0};
    std::thread blocker([&] {
        using Clock = std::chrono::steady_clock;
        std::map<int, Clock::time_point> seen;
        while (!done) {
            for (const Child& child : children()) {
                if (child.type != "renderer" && child.type != "gpu-process") continue;
                // CEF's sandbox ends this process too when a child disappears while it is
                // still being set up, so give it a moment.
                const auto first = seen.emplace(child.pid, Clock::now()).first->second;
                if (Clock::now() - first < std::chrono::milliseconds(50)) continue;
                end_process(child.pid);
                seen.erase(child.pid);
                ++(child.type == "renderer" ? pages : graphics);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    const bool started = ui::cef::initialize();   // as the app does, not as the daemon
    check(started, "the browser starts");
    if (started) {
        // Chromium gives up, and by default ends the whole program, after nine failures.
        const auto page = ui::cef::headless_fetch_start("data:text/html,<body>hello", 300, "");
        for (int i = 0; page && i < 600 && graphics < 12; ++i) ui::cef::headless_pump(50);
        if (page) ui::cef::headless_fetch_take(page);
        check(ui::cef::children_blocked(), "the browser knows that its processes are blocked");
        ui::cef::headless_close_all();   // what the app does then
        ui::cef::shutdown_when_closed();
        check(!ui::cef::initialized(), "the browser stops");
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const int before = graphics;
        std::this_thread::sleep_for(std::chrono::seconds(3));
        check(graphics == before, "nothing is started any more");
    }
    done = true;
    blocker.join();
    std::printf("ended %d graphics and %d page processes\n", graphics.load(), pages.load());
    check(graphics >= 12 && pages > 0, "the processes were blocked");
    check(true, "this process lives on");
}

int run(bool blocked) {
    const auto cache = std::filesystem::temp_directory_path() /
#ifdef _WIN32
        (blocked ? "chudware_cef_blocked_test" : "chudware_cef_sandbox_test");
    // This process keeps its log open there until it ends, so the next run clears the folder.
    std::error_code stale;
    std::filesystem::remove_all(cache, stale);
    _putenv_s("CHUDWARE_CEF_CACHE_ROOT", cache.string().c_str());
#else
        ("chudware_cef_sandbox_" + std::to_string(::getpid()));
    ::setenv("CHUDWARE_CEF_CACHE_ROOT", cache.c_str(), 1);
#endif
    std::filesystem::create_directories(cache);

    if (blocked) {
        run_blocked();
        ui::cef::headless_close_all();
        ui::cef::shutdown();
        std::error_code ec;
        std::filesystem::remove_all(cache, ec);
        std::fflush(nullptr);
        return g_failures ? 1 : 0;
    }

    check(ui::cef::initialize(true), "the browser starts");
    if (g_failures) return 1;
    const auto page = ui::cef::headless_fetch(
        "data:text/html,<body><script>document.body.textContent='six by seven is '+6*7</script>", 300);
    check(page.ok && page.html.find("six by seven is 42") != std::string::npos,
          "a page loads and its script runs");

    int renderers = 0;
    bool off = false;
    for (const Child& child : children()) {
        std::printf("child %-12s %s\n", child.type.c_str(), child.facts.c_str());
        off = off || child.command_line.find("--no-sandbox") != std::string::npos;
        if (child.type != "renderer") continue;
        ++renderers;
        if (!off) check(child.sandboxed, "the page's process is sandboxed");
    }
    check(renderers > 0, "the page runs in a process of its own");
    int code = g_failures ? 1 : 0;
    if (!code && off) {
#ifdef _WIN32
        check(false, "the sandbox is on");
        code = 1;
#else
        std::puts("skipped: this system does not let Chromium start its sandbox (a container, or running as root)");
        code = 77;
#endif
    }
    ui::cef::headless_close_all();
    ui::cef::shutdown();
    std::error_code ec;
    std::filesystem::remove_all(cache, ec);
    std::fflush(nullptr);
    return code;
}

}  // namespace

#ifdef _WIN32
int chudwareMain(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
    const bool blocked = argc > 1 && std::string(argv[1]) == "--blocked";
#ifndef _WIN32
    // The app's browser needs a display, unlike the daemon's, which the other test starts.
    const char* display = std::getenv("DISPLAY");
    if (blocked && !(display && *display)) {
        ::execlp("xvfb-run", "xvfb-run", "-a", argv[0], argv[1], static_cast<char*>(nullptr));
        std::puts("skipped: no display, and xvfb-run is not installed");
        return 77;
    }
#endif
    ui::cef::stash_args(argc, argv);
    return run(blocked);
}
