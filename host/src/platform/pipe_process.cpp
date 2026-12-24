#include "pipe_process.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "util/host_tool_env.h"
#endif

namespace chudware::platform {

namespace fs = std::filesystem;

#ifdef _WIN32

namespace {
// CommandLineToArgvW's backslash and quote rules.
std::wstring quoted(const std::wstring& arg) {
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') { ++slashes; continue; }
        out.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        out.push_back(c);
    }
    out.append(2 * slashes, L'\\');
    out.push_back(L'"');
    return out;
}
void close(HANDLE& h) {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    h = nullptr;
}
}  // namespace

struct PipeProcess::Impl {
    std::mutex lock;  // job, against kill()
    HANDLE process = nullptr, input = nullptr, job = nullptr;
    ~Impl() { close(input); close(process); close(job); }
};

bool PipeProcess::start(const std::vector<std::string>& argv, const std::string& log,
                        std::string& error) {
    const auto failed = [&](const char* what) {
        error = std::string(what) + " (Windows error " + std::to_string(GetLastError()) + ")";
        return false;
    };
    std::wstring command;
    for (const auto& arg : argv)
        command += (command.empty() ? L"" : L" ") + quoted(fs::u8path(arg).wstring());
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE reader = nullptr;
    if (!CreatePipe(&reader, &impl_->input, &inherit, 1 << 20)) return failed("no pipe");
    SetHandleInformation(impl_->input, HANDLE_FLAG_INHERIT, 0);
    HANDLE out = CreateFileW(fs::u8path(log).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) { failed("no log file"); close(reader); return false; }

    // Only these two handles, not every inheritable one another thread has open.
    HANDLE handles[] = {reader, out};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    STARTUPINFOEXW info{};
    info.StartupInfo.cb = sizeof info;
    info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    info.StartupInfo.hStdInput = reader;
    info.StartupInfo.hStdOutput = info.StartupInfo.hStdError = out;
    info.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    PROCESS_INFORMATION child{};
    bool ok = InitializeProcThreadAttributeList(info.lpAttributeList, 1, 0, &size) != 0;
    if (ok) {
        ok = UpdateProcThreadAttribute(info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles, sizeof handles, nullptr, nullptr) &&
             CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, nullptr, &info.StartupInfo, &child);
        if (!ok) failed("the program did not start");
        DeleteProcThreadAttributeList(info.lpAttributeList);
    } else {
        failed("the program did not start");
    }
    close(reader);
    close(out);
    if (!ok) return false;
    // It must not outlive Chudware, also when Chudware crashes.
    impl_->job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(impl_->job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
    AssignProcessToJobObject(impl_->job, child.hProcess);
    ResumeThread(child.hThread);
    CloseHandle(child.hThread);
    impl_->process = child.hProcess;
    return true;
}

bool PipeProcess::write(const void* data, std::size_t size) {
    const char* at = static_cast<const char*>(data);
    while (size) {
        DWORD done = 0;
        const DWORD part = static_cast<DWORD>(size < (1u << 20) ? size : (1u << 20));
        if (!impl_->input || !WriteFile(impl_->input, at, part, &done, nullptr)) return false;
        at += done;
        size -= done;
    }
    return true;
}

int PipeProcess::finish() {
    close(impl_->input);
    if (!impl_->process) return -1;
    WaitForSingleObject(impl_->process, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(impl_->process, &code);
    close(impl_->process);
    return static_cast<int>(code);
}

void PipeProcess::kill() {
    std::lock_guard<std::mutex> hold(impl_->lock);
    if (impl_->job) TerminateJobObject(impl_->job, 1);
}

#elif defined(__EMSCRIPTEN__)

struct PipeProcess::Impl {};
bool PipeProcess::start(const std::vector<std::string>&, const std::string&, std::string& error) {
    error = "helper programs do not run in the browser";
    return false;
}
bool PipeProcess::write(const void*, std::size_t) { return false; }
int PipeProcess::finish() { return -1; }
void PipeProcess::kill() {}

#else

struct PipeProcess::Impl {
    std::mutex lock;  // pid, against kill()
    pid_t pid = -1;
    int input = -1;
    ~Impl() { if (input >= 0) ::close(input); }
};

bool PipeProcess::start(const std::vector<std::string>& argv, const std::string& log,
                        std::string& error) {
    int ends[2];
    if (::pipe(ends) != 0) { error = std::strerror(errno); return false; }
    for (int& fd : ends) {  // above the standard streams, and closed in every child
        const int high = ::fcntl(fd, F_DUPFD_CLOEXEC, 3);
        ::close(fd);
        fd = high;
    }
    std::vector<char*> args;
    for (const auto& arg : argv) args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);
    posix_spawn_file_actions_adddup2(&actions, ends[0], 0);
    posix_spawn_file_actions_addopen(&actions, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_adddup2(&actions, 1, 2);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attributes, &none);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK);
    const util::HostToolEnv env;  // without the app's own library paths
    const int failed = ::posix_spawnp(&impl_->pid, args[0], &actions, &attributes, args.data(),
                                      env.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    ::close(ends[0]);
    impl_->input = ends[1];
    if (failed) { impl_->pid = -1; error = std::strerror(failed); return false; }
    return true;
}

bool PipeProcess::write(const void* data, std::size_t size) {
    // A program that has ended must give an error here, not end Chudware.
    sigset_t pipe;
    sigemptyset(&pipe);
    sigaddset(&pipe, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
    const char* at = static_cast<const char*>(data);
    while (size) {
        const ssize_t done = ::write(impl_->input, at, size);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) return false;
        at += done;
        size -= static_cast<std::size_t>(done);
    }
    return true;
}

int PipeProcess::finish() {
    if (impl_->input >= 0) ::close(impl_->input);
    impl_->input = -1;
    if (impl_->pid < 0) return -1;
    // Wait without collecting it, so kill() cannot hit a process number that is in use again.
    siginfo_t info;
    while (::waitid(P_PID, static_cast<id_t>(impl_->pid), &info, WEXITED | WNOWAIT) < 0 &&
           errno == EINTR) {}
    std::lock_guard<std::mutex> hold(impl_->lock);
    int status = 0;
    while (::waitpid(impl_->pid, &status, 0) < 0 && errno == EINTR) {}
    impl_->pid = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

void PipeProcess::kill() {
    std::lock_guard<std::mutex> hold(impl_->lock);
    if (impl_->pid > 0) ::kill(-impl_->pid, SIGKILL);
}

#endif

PipeProcess::PipeProcess() : impl_(new Impl) {}
PipeProcess::~PipeProcess() {
    kill();
    finish();
}

std::string programOnPath(const std::string& name) {
#ifdef _WIN32
    wchar_t found[4096];
    const DWORD size = SearchPathW(nullptr, fs::u8path(name).c_str(), L".exe", 4096, found, nullptr);
    return size && size < 4096 ? fs::path(found).u8string() : std::string();
#else
    const char* path = std::getenv("PATH");
    std::string rest = path ? path : "";
    while (!rest.empty()) {
        const std::size_t end = rest.find(':');
        const fs::path file = fs::path(rest.substr(0, end)) / name;
        std::error_code ec;
        const auto status = fs::status(file, ec);
        if (!ec && fs::is_regular_file(status) &&
            (status.permissions() & fs::perms::others_exec) != fs::perms::none)
            return file.string();
        rest = end == std::string::npos ? "" : rest.substr(end + 1);
    }
    return {};
#endif
}

}  // namespace chudware::platform
