// Child-process capture: util::run_process and firmware::run_capture. This program is its
// own child: `test_subprocess --child <mode> ...` plays the helper program.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "firmware/subprocess.h"
#include "util/platform_paths.h"
#include "util/subprocess.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

using chudware::firmware::run_capture;
using chudware::util::ProcessOptions;
using chudware::util::run_process;
using Clock = std::chrono::steady_clock;

namespace {

constexpr int kMiB = 1024 * 1024;

bool emit(int fd, const char* data, std::size_t size) {
#ifdef _WIN32
    return _write(fd, data, static_cast<unsigned>(size)) == static_cast<int>(size);
#else
    while (size) {
        const ssize_t n = ::write(fd, data, size);
        if (n <= 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
#endif
}

std::vector<std::string> self(std::vector<std::string> args) {
    args.insert(args.begin(), {chudware::platform::executablePath(), "--child"});
    return args;
}

int child(const std::vector<std::string>& args) {
#ifdef _WIN32
    _setmode(1, _O_BINARY);
    _setmode(2, _O_BINARY);
#endif
    const std::string& mode = args.at(0);
    const std::string block(8192, 'x');
    if (mode == "write") {  // write <stdout bytes> <stderr bytes> <exit code>
        std::size_t left[2] = {std::stoul(args.at(1)), std::stoul(args.at(2))};
        while (left[0] || left[1]) {
            for (int i = 0; i < 2; ++i) {
                const std::size_t count = std::min(left[i], block.size());
                if (count && !emit(i + 1, block.data(), count)) return 99;
                left[i] -= count;
            }
        }
        return std::stoi(args.at(3));
    }
    if (mode == "flood") {
        while (emit(1, block.data(), block.size())) {}
        return 99;
    }
    if (mode == "sleep") {
        std::this_thread::sleep_for(std::chrono::minutes(5));
        return 0;
    }
#ifdef _WIN32
    if (mode == "orphan") {  // leave a descendant that holds stdout, print its pid, exit
        wchar_t path[32768];
        GetModuleFileNameW(nullptr, path, 32768);
        std::wstring command = L"\"" + std::wstring(path) + L"\" --child sleep";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(path, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                            nullptr, nullptr, &startup, &process)) return 98;
        const std::string pid = std::to_string(process.dwProcessId);
        return emit(1, pid.data(), pid.size()) ? 0 : 99;
    }
    if (mode == "temp") {  // print the temp folder Windows gives this process
        const std::string temp = std::filesystem::temp_directory_path().u8string();
        return emit(1, temp.data(), temp.size()) ? 0 : 99;
    }
    if (mode == "has-window") return GetConsoleWindow() ? 1 : 0;
    if (mode == "capture") return run_capture(self({args.at(1)}), "", 60).returncode;
    if (mode == "process") return run_process(self({args.at(1)})).exit_code;
#endif
    return 97;
}

void report(const char* what, int bytes, Clock::time_point start) {
    const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
    MESSAGE(what << ": " << bytes / kMiB << " MiB in " << seconds << " s, "
                 << bytes / kMiB / seconds << " MiB/s");
}

}  // namespace

// A capture loop that sleeps 10 ms for each pipe-full (4 to 8 KB) needs at least 40 s for
// this much output; the deadline is far above what moving it through a pipe takes.
TEST_CASE("bulk output is captured as fast as the child writes it") {
    constexpr int bytes = 32 * kMiB;
    SUBCASE("run_process") {
        ProcessOptions options;
        options.max_output_bytes = bytes;
        const auto start = Clock::now();
        const auto result = run_process(self({"write", std::to_string(bytes), "0", "7"}), options);
        report("run_process", bytes, start);
        CHECK_FALSE(result.timed_out);
        CHECK_FALSE(result.output_truncated);
        CHECK(result.exit_code == 7);
        CHECK(result.output.size() == static_cast<std::size_t>(bytes));
    }
    SUBCASE("run_capture") {
        const auto start = Clock::now();
        const auto result = run_capture(self({"write", std::to_string(bytes), "0", "7"}), "", 30,
                                        false, 2u * bytes);
        report("run_capture", bytes, start);
        CHECK_FALSE(result.timed_out);
        CHECK_FALSE(result.output_limit_exceeded);
        CHECK(result.returncode == 7);
        CHECK(result.stdout_text.size() == static_cast<std::size_t>(bytes));
    }
}

TEST_CASE("the last output before exit is never dropped") {
    constexpr int runs = 100;
    int complete = 0;
    const auto start = Clock::now();
    for (int i = 0; i < runs; ++i) {
        const auto result = run_process(self({"write", "5000", "200", "0"}));
        complete += result.exit_code == 0 && result.output == std::string(5200, 'x');
    }
    MESSAGE("short child: " << std::chrono::duration<double, std::milli>(
        Clock::now() - start).count() / runs << " ms each");
    CHECK(complete == runs);
}

TEST_CASE("stdout and stderr are both drained and kept apart") {
    const auto result = run_capture(self({"write", "1000000", "700000", "0"}), "", 60, false,
                                    4u * kMiB);
    CHECK(result.returncode == 0);
    CHECK(result.stdout_text == std::string(1000000, 'x'));
    CHECK(result.stderr_text == std::string(700000, 'x'));
}

TEST_CASE("output over the cap is drained and cut, or refused") {
    ProcessOptions options;
    options.max_output_bytes = 1000;
    const auto cut = run_process(self({"write", "1000000", "0", "3"}), options);
    CHECK(cut.exit_code == 3);
    CHECK(cut.output_truncated);
    CHECK(cut.output.size() == 1000);

    const auto refused = run_capture(self({"flood"}), "", 60, false, 100000);
    CHECK(refused.output_limit_exceeded);
    CHECK_FALSE(refused.timed_out);
    CHECK(refused.returncode == -1);
}

TEST_CASE("the deadline ends a silent child and one that never stops writing") {
    ProcessOptions options;
    options.timeout = std::chrono::milliseconds(500);
    options.max_output_bytes = 1000;
    for (const char* mode : {"sleep", "flood"}) {
        CAPTURE(mode);
        const auto result = run_process(self({mode}), options);
        CHECK(result.timed_out);
        CHECK(result.output.size() <= 1000);
    }
    const auto result = run_capture(self({"sleep"}), "", 0.5);
    CHECK(result.timed_out);
    CHECK(result.returncode == -1);
}

#ifdef _WIN32
TEST_CASE("a descendant holding the pipe neither delays the result nor outlives it") {
    const auto gone = [](const std::string& text) {
        REQUIRE_FALSE(text.empty());
        const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, std::stoul(text));
        if (!process) return true;
        const DWORD wait = WaitForSingleObject(process, 30000);
        CloseHandle(process);
        return wait == WAIT_OBJECT_0;
    };
    ProcessOptions options;
    options.timeout = std::chrono::minutes(1);
    const auto result = run_process(self({"orphan"}), options);
    CHECK_FALSE(result.timed_out);
    CHECK(result.exit_code == 0);
    CHECK(gone(result.output));

    // run_capture waits for end of output instead, so here the deadline ends the tree.
    const auto held = run_capture(self({"orphan"}), "", 5);
    CHECK(held.timed_out);
    CHECK(gone(held.stdout_text));
}

TEST_CASE("a minimal environment still has a writable temp folder") {
    // Without one Windows answers C:\Windows, which Renode could not write to.
    const auto folder = std::filesystem::temp_directory_path();
    const auto result = run_capture(self({"temp"}), folder.u8string(), 60, true);
    REQUIRE(result.returncode == 0);
    CHECK(std::filesystem::equivalent(std::filesystem::u8path(result.stdout_text), folder));
}

TEST_CASE("a parent without a console starts tools without opening a console window") {
    wchar_t path[32768];
    GetModuleFileNameW(nullptr, path, 32768);
    for (const wchar_t* runner : {L"capture", L"process"}) {
        CAPTURE(std::wstring(runner) == L"capture");
        std::wstring command = L"\"" + std::wstring(path) + L"\" --child " + runner + L" has-window";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION process{};
        // DETACHED_PROCESS is how chudware-hostd itself is started.
        REQUIRE(CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS,
                               nullptr, nullptr, &startup, &process));
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD code = 99;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CHECK(code == 0);
    }
}
#endif

#ifdef __linux__
TEST_CASE("tools start without the packaged app's library folders") {
    // The launcher puts <program folder>/../lib and a folder below it first.
    const auto program = std::filesystem::path(chudware::platform::executablePath());
    const std::string ours = (program.parent_path().parent_path() / "lib").string();
    const char* const set = std::getenv("LD_LIBRARY_PATH");
    const std::string old = set ? set : "";
    ::setenv("LD_LIBRARY_PATH", (ours + "/cxxrt-34:" + ours + ":/opt/kept").c_str(), 1);
    const std::vector<std::string> print = {"/bin/sh", "-c", "printf %s \"${LD_LIBRARY_PATH-unset}\""};
    const auto process = run_process(print).output;
    const auto capture = run_capture(print, "", 30).stdout_text;
    ::setenv("LD_LIBRARY_PATH", ours.c_str(), 1);
    const auto alone = run_process(print).output;
    if (set) ::setenv("LD_LIBRARY_PATH", old.c_str(), 1);
    else ::unsetenv("LD_LIBRARY_PATH");
    CHECK(process == "/opt/kept");
    CHECK(capture == "/opt/kept");
    CHECK(alone == "unset");
}
#endif

int main(int argc, char** argv) {
    if (argc > 2 && std::string(argv[1]) == "--child")
        return child(std::vector<std::string>(argv + 2, argv + argc));
    return doctest::Context(argc, argv).run();
}
