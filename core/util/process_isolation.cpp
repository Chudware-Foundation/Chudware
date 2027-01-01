// Fault isolation for OCCT shape builders. Strict fillets use a fresh executable;
// legacy blend callbacks retain their existing POSIX fork policy.
#if !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "util/process_isolation.h"
#include "util/parent_death.h"
#include "util/platform_paths.h"
#include "util/thread_pool.h"
#include "security/integrity.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <istream>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>
#include <thread>

#include <BinTools.hxx>
#include <BinTools_ShapeSet.hxx>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <dirent.h>
#include <dlfcn.h>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <cstddef>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif
#if defined(__APPLE__)
#include <crt_externs.h>
#else
extern char** environ;
#endif
#if defined(__linux__) && defined(__GLIBC__)
#if !__GLIBC_PREREQ(2, 34)
#define CHUDWARE_WORKER_POST_EXEC_CLOSE
#endif
#elif !defined(__APPLE__) || !defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
#define CHUDWARE_WORKER_POST_EXEC_CLOSE
#endif
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <csignal>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#endif

#if defined(__unix__) || defined(__APPLE__) || defined(_WIN32)
#define CHUDWARE_SHAPE_WORKER 1
#endif

namespace chudware::util {

bool shape_isolation_enabled() {
    const char* v = std::getenv("CHUDWARE_BLEND_ISOLATION");
    return !v || (v[0] != '0' || v[1] != '\0');
}

namespace {
// A process where fork() is unsafe cannot use fork-isolation at all, and must not pay the
// timeout for every blend it ever builds.
//
// fork() in a MULTITHREADED process gives the child a snapshot of every lock, so if another
// thread held the malloc arena at fork time the child deadlocks on its first allocation - and
// OCCT allocates immediately. That is not hypothetical: the desktop GUI links libchudware
// in-process alongside its worker-bridge and RPC threads, and CHUDWARE_SHOT=fea went from a
// 90 s scenario to a hard hang because each blend burned the full child timeout.
//
// Under the default policy a timeout retires legacy fork-isolation and retries
// in process. Strict executable workers are independent of this state.
std::atomic<bool> g_fork_unusable{false};
// Private to the forked advisory child. Its outer boundary already contains all
// nested geometry and must never inherit the ordinary blend fallback policy.
bool g_bounded_task = false;

#if defined(__unix__) || defined(__APPLE__)
// Two forks at once hang in a process that has loaded OpenBLAS: each runs its fork handler,
// which joins the same BLAS threads. The children themselves run side by side.
pid_t fork_alone() {
    static std::mutex one_at_a_time;
    const std::lock_guard<std::mutex> lock(one_at_a_time);  // the child unlocks its own copy
    return ::fork();
}

// Sleeps until a spawned child may have exited or `deadline` passes. On Linux a pidfd wakes
// the parent the moment the build finishes; an escalating nap (up to ~13 ms of dead time per
// blend) remains the fallback where pidfds are unavailable.
class ChildWaiter {
public:
    explicit ChildWaiter(pid_t pid) {
#if defined(__linux__) && defined(SYS_pidfd_open)
        fd_ = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
#else
        (void)pid;
#endif
    }
    ~ChildWaiter() {
        if (fd_ >= 0) ::close(fd_);
    }
    ChildWaiter(const ChildWaiter&) = delete;
    ChildWaiter& operator=(const ChildWaiter&) = delete;

    void pause(std::chrono::steady_clock::time_point deadline) {
        if (fd_ >= 0) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now()).count() + 1;
            struct pollfd pfd = {fd_, POLLIN, 0};
            ::poll(&pfd, 1, static_cast<int>(std::clamp<long long>(remaining, 0, 250)));
            return;
        }
        ::usleep(nap_);
        if (nap_ < 10000) nap_ *= 2;
    }

private:
    int fd_ = -1;
    useconds_t nap_ = 200;
};
#endif
}  // namespace

bool shape_isolation_active() {
#if defined(__unix__) || defined(__APPLE__)
    return !g_bounded_task && !g_fork_unusable.load(std::memory_order_relaxed) &&
           shape_isolation_enabled();
#else
    return false;
#endif
}



IsolatedShapeResult isolate_shape_build(const std::function<TopoDS_Shape()>& build,
                                        std::chrono::milliseconds timeout,
                                        std::string* sidecar,
                                        bool retry_after_timeout) {
    using Failure = ShapeBuildFailure;
    if (sidecar) sidecar->clear();
    // Called only inside an expendable child to exercise its watchdog.
    const auto inject_test_delay = [] {
        if (const char* delay = std::getenv("CHUDWARE_TEST_BLEND_DELAY_MS")) {
            const long ms = std::strtol(delay, nullptr, 10);
            if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
    };
    auto in_process = [&]() -> IsolatedShapeResult {
        if (sidecar) sidecar->clear();
        if (g_bounded_task) inject_test_delay();
        try {
            TopoDS_Shape s = build();
            if (s.IsNull()) {
                if (sidecar && retry_after_timeout) sidecar->clear();
                return {false, {}, Failure::construction};
            }
            return {true, std::move(s), Failure::none};
        } catch (...) {
            if (sidecar) sidecar->clear();
            return {false, {}, Failure::construction};
        }
    };
#if defined(__unix__) || defined(__APPLE__)
    // Arbitrary callbacks cannot safely be run after fork in a multithreaded
    // host. Strict callers must use ShapeBuildExecSession instead.
    if (!retry_after_timeout && !g_bounded_task && shape_isolation_enabled())
        return {false, {}, Failure::unavailable};
    if (g_bounded_task || g_fork_unusable.load(std::memory_order_relaxed) ||
        !shape_isolation_enabled()) return in_process();

    // Distinguish a normal null build, transport failure and child crash.
    enum class ChildExit : int { success = 0, construction = 101, unavailable = 103 };

    // Honour TMPDIR: /tmp can be a tiny tmpfs, and a large blended shape is megabytes.
    std::string tmpl;
    if (const char* tmpdir = std::getenv("TMPDIR"); tmpdir && *tmpdir) {
        tmpl = tmpdir;
        if (tmpl.back() != '/') tmpl.push_back('/');
    } else {
        tmpl = "/tmp/";
    }
    tmpl += "chudware-blend-XXXXXX";
    std::vector<char> path(tmpl.begin(), tmpl.end());
    path.push_back('\0');
    const int fd = ::mkstemp(path.data());
    if (fd < 0) return {};
    const std::string filename(path.data());

    const pid_t pid = fork_alone();
    if (pid < 0) {
        ::close(fd);
        ::unlink(filename.c_str());
        return {};
    }
    if (pid == 0) {
        chudware::pool::mark_forked_child();
        // The child inherits every signal disposition of the host process, so a crash in
        // OCCT would run the HOST's fatal handler inside the child: doctest prints "test
        // case CRASHED" and mangles the harness (this test passed unoptimized and crashed
        // the release LTO build), and a packaged app would run its crash reporter from a
        // process whose only job is to die quietly. The contract here is "a signal means
        // the geometry killed OCCT and the parent reports a failed feature", which needs
        // the DEFAULT disposition: terminate, no handler.
        for (const int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP}) {
            ::signal(sig, SIG_DFL);
        }
        ChildExit result = ChildExit::unavailable;
        try {
            if (const char* fault = std::getenv("CHUDWARE_TEST_BLEND_SIGSEGV");
                fault && fault[0] == '1') {
                ::raise(SIGSEGV);
            }
            TopoDS_Shape s = build();
            if (s.IsNull()) {
                result = ChildExit::construction;
            } else {
                try {
                    // Payload: [u64 sidecar length][sidecar bytes][BinTools shape].
                    std::ofstream out(filename, std::ios::binary | std::ios::trunc);
                    const std::uint64_t n = sidecar ? sidecar->size() : 0;
                    out.write(reinterpret_cast<const char*>(&n), sizeof(n));
                    if (sidecar)
                        out.write(sidecar->data(), static_cast<std::streamsize>(n));
                    BinTools::Write(s, out);
                    out.close();
                    if (out) result = ChildExit::success;
                } catch (...) {
                    // Serialization and temporary-file failures are unavailable.
                }
            }
        } catch (...) {
            result = ChildExit::construction;
        }
        ::close(fd);
        ::_exit(static_cast<int>(result));
    }

    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    ChildWaiter waiter(pid);
    for (;;) {
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid) break;
        if (got < 0 && errno != EINTR) {
            // ECHILD means the process is no longer ours; never signal a reused PID.
            if (errno != ECHILD) {
                ::kill(pid, SIGKILL);
                while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            }
            ::close(fd);
            ::unlink(filename.c_str());
            g_fork_unusable.store(true, std::memory_order_relaxed);
            return in_process();
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            ::close(fd);
            ::unlink(filename.c_str());
            g_fork_unusable.store(true, std::memory_order_relaxed);
            return in_process();
        }
        waiter.pause(deadline);
    }
    ::close(fd);
    if (WIFSIGNALED(status)) {
        ::unlink(filename.c_str());
        return {false, {}, Failure::crash};
    }
    if (!WIFEXITED(status)) {
        ::unlink(filename.c_str());
        return {false, {}, Failure::unavailable};
    }
    const int child_exit = WEXITSTATUS(status);
    if (child_exit == static_cast<int>(ChildExit::construction)) {
        ::unlink(filename.c_str());
        return {false, {}, Failure::construction};
    }
    if (child_exit == static_cast<int>(ChildExit::unavailable)) {
        ::unlink(filename.c_str());
        return {false, {}, Failure::unavailable};
    }
    if (child_exit != static_cast<int>(ChildExit::success)) {
        ::unlink(filename.c_str());
        return {false, {}, Failure::crash};
    }
    TopoDS_Shape shape;
    std::string side;
    try {
        std::ifstream in(filename, std::ios::binary);
        std::uint64_t n = 0;
        in.read(reinterpret_cast<char*>(&n), sizeof(n));
        if (!in || n > (std::uint64_t{1} << 32)) throw std::runtime_error("bad payload");
        side.resize(static_cast<std::size_t>(n));
        in.read(side.data(), static_cast<std::streamsize>(n));
        if (!in) throw std::runtime_error("bad payload");
        BinTools::Read(shape, in);
        if (shape.IsNull()) throw std::runtime_error("bad shape payload");
    } catch (...) {
        ::unlink(filename.c_str());
        return {false, {}, Failure::unavailable};
    }
    ::unlink(filename.c_str());
    if (sidecar) *sidecar = std::move(side);
    return {true, std::move(shape), Failure::none};
#else
    (void)timeout;
    return in_process();
#endif
}

#if defined(CHUDWARE_SHAPE_WORKER)
namespace {

enum class ExecExit : int { success = 0, construction = 101, unavailable = 103,
                            timed_out = 104, not_served = 105 };
#if !defined(_WIN32)
constexpr int kWorkerInput = 3;
constexpr int kWorkerOutput = 4;
#endif
#if defined(__linux__)
constexpr int kWorkerExecutable = 5;
#endif

// How a worker process ended. `code` is the exit status of one that `exited`.
enum class WorkerEnd { unavailable, timed_out, crashed, exited };
struct WorkerExit {
    WorkerEnd end = WorkerEnd::unavailable;
    int code = 0;
};

// Most memory one decode may take: enough for any model this computer can open, without
// letting a damaged file push everything else out.
std::uint64_t decode_memory_limit() {
#if defined(_WIN32)
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    const std::uint64_t total = ::GlobalMemoryStatusEx(&memory) ? memory.ullTotalPhys : 0;
#else
    const long pages = ::sysconf(_SC_PHYS_PAGES), page = ::sysconf(_SC_PAGESIZE);
    const std::uint64_t total = pages > 0 && page > 0
        ? static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page) : 0;
#endif
    return total ? total / 4 * 3 : std::uint64_t{4} << 30;
}

#if defined(_WIN32)
std::ptrdiff_t fd_read(int fd, void* data, std::size_t size) {
    return ::_read(fd, data, static_cast<unsigned>(size));
}
std::ptrdiff_t fd_write(int fd, const void* data, std::size_t size) {
    return ::_write(fd, data, static_cast<unsigned>(size));
}
std::int64_t fd_seek(int fd, std::int64_t offset, int whence) {
    return ::_lseeki64(fd, offset, whence);
}
std::int64_t fd_size(int fd) { return ::_filelengthi64(fd); }
void fd_close(int fd) { ::_close(fd); }
#else
std::ptrdiff_t fd_read(int fd, void* data, std::size_t size) {
    ssize_t n;
    do { n = ::read(fd, data, size); } while (n < 0 && errno == EINTR);
    return n;
}
std::ptrdiff_t fd_write(int fd, const void* data, std::size_t size) {
    ssize_t n;
    do { n = ::write(fd, data, size); } while (n < 0 && errno == EINTR);
    return n;
}
std::int64_t fd_seek(int fd, std::int64_t offset, int whence) {
    return ::lseek(fd, static_cast<off_t>(offset), whence);
}
std::int64_t fd_size(int fd) {
    struct stat st{};
    return ::fstat(fd, &st) == 0 ? static_cast<std::int64_t>(st.st_size) : -1;
}
void fd_close(int fd) { ::close(fd); }
#endif

// The input is serialized once per search; both streams use bounded buffers,
// rather than copying a potentially large B-rep into temporary strings.
class FdOutputBuffer : public std::streambuf {
public:
    explicit FdOutputBuffer(int fd) : fd_(fd) {
        setp(buffer_.data(), buffer_.data() + buffer_.size());
    }
protected:
    int sync() override {
        const char* data = pbase();
        std::size_t remaining = static_cast<std::size_t>(pptr() - pbase());
        while (remaining) {
            const std::ptrdiff_t n = fd_write(fd_, data, remaining);
            if (n <= 0) return -1;
            data += n;
            remaining -= static_cast<std::size_t>(n);
        }
        setp(buffer_.data(), buffer_.data() + buffer_.size());
        return 0;
    }
    int_type overflow(int_type value) override {
        if (sync() != 0) return traits_type::eof();
        if (!traits_type::eq_int_type(value, traits_type::eof())) {
            *pptr() = traits_type::to_char_type(value);
            pbump(1);
        }
        return traits_type::not_eof(value);
    }
    pos_type seekoff(off_type offset, std::ios_base::seekdir direction,
                     std::ios_base::openmode mode) override {
        if (!(mode & std::ios_base::out)) return pos_type(off_type(-1));
        if (direction == std::ios_base::cur && offset == 0) {
            const std::int64_t position = fd_seek(fd_, 0, SEEK_CUR);
            return position < 0 ? pos_type(off_type(-1))
                                : pos_type(position + (pptr() - pbase()));
        }
        if (sync() != 0) return pos_type(off_type(-1));
        const int whence = direction == std::ios_base::beg ? SEEK_SET :
                           direction == std::ios_base::cur ? SEEK_CUR : SEEK_END;
        const std::int64_t position = fd_seek(fd_, offset, whence);
        return position < 0 ? pos_type(off_type(-1)) : pos_type(position);
    }
    pos_type seekpos(pos_type position, std::ios_base::openmode mode) override {
        return seekoff(static_cast<off_type>(position), std::ios_base::beg, mode);
    }
private:
    int fd_;
    std::array<char, 16384> buffer_{};
};

class FdInputBuffer : public std::streambuf {
public:
    explicit FdInputBuffer(int fd) : fd_(fd) { setg(buffer_.data(), buffer_.data(), buffer_.data()); }
    bool failed() const { return failed_; }
protected:
    int_type underflow() override {
        if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
        const std::ptrdiff_t n = fd_read(fd_, buffer_.data(), buffer_.size());
        if (n < 0) failed_ = true;
        if (n <= 0) return traits_type::eof();
        setg(buffer_.data(), buffer_.data(), buffer_.data() + n);
        return traits_type::to_int_type(*gptr());
    }
    pos_type seekoff(off_type offset, std::ios_base::seekdir direction,
                     std::ios_base::openmode mode) override {
        if (!(mode & std::ios_base::in)) return pos_type(off_type(-1));
        const std::int64_t unread = egptr() - gptr();
        if (direction == std::ios_base::cur && offset == 0) {
            const std::int64_t position = fd_seek(fd_, 0, SEEK_CUR);
            return position < 0 ? pos_type(off_type(-1)) : pos_type(position - unread);
        }
        const int whence = direction == std::ios_base::beg ? SEEK_SET :
                           direction == std::ios_base::cur ? SEEK_CUR : SEEK_END;
        const std::int64_t adjustment = direction == std::ios_base::cur ? unread : 0;
        const std::int64_t position = fd_seek(fd_, offset - adjustment, whence);
        if (position < 0) {
            failed_ = true;
            return pos_type(off_type(-1));
        }
        setg(buffer_.data(), buffer_.data(), buffer_.data());
        return pos_type(position);
    }
    pos_type seekpos(pos_type position, std::ios_base::openmode mode) override {
        return seekoff(static_cast<off_type>(position), std::ios_base::beg, mode);
    }
private:
    int fd_;
    bool failed_ = false;
    std::array<char, 16384> buffer_{};
};

#if defined(_WIN32)
struct OwnedHandle {
    HANDLE value = nullptr;
    OwnedHandle() = default;
    explicit OwnedHandle(HANDLE handle) : value(handle) {}
    OwnedHandle(const OwnedHandle&) = delete;
    OwnedHandle& operator=(const OwnedHandle&) = delete;
    ~OwnedHandle() { if (valid()) ::CloseHandle(value); }
    bool valid() const { return value && value != INVALID_HANDLE_VALUE; }
};

bool set_token_integrity(HANDLE token, DWORD level) {
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
    SID sid{};
    if (!::InitializeSid(&sid, &authority, 1)) return false;
    *::GetSidSubAuthority(&sid, 0) = level;
    TOKEN_MANDATORY_LABEL label{};
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    label.Label.Sid = &sid;
    return ::SetTokenInformation(token, TokenIntegrityLevel, &label,
                                 sizeof(label) + ::GetLengthSid(&sid)) != 0;
}

// Let the token's own user open what its processes create. An elevated session grants that to
// Administrators only, a group the restricted token no longer counts as, so its process could
// not even open itself: it failed to start, or never finished starting.
bool grant_own_user(HANDLE token) {
    const auto read = [&](TOKEN_INFORMATION_CLASS what) {
        DWORD size = 0;
        ::GetTokenInformation(token, what, nullptr, 0, &size);
        std::vector<unsigned char> data(size);
        if (!size || !::GetTokenInformation(token, what, data.data(), size, &size)) data.clear();
        return data;
    };
    const auto user = read(TokenUser), current = read(TokenDefaultDacl);
    if (user.empty() || current.empty()) return false;
    EXPLICIT_ACCESSW entry{};
    entry.grfAccessPermissions = GENERIC_ALL;
    entry.grfAccessMode = GRANT_ACCESS;
    entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    entry.Trustee.TrusteeType = TRUSTEE_IS_USER;
    entry.Trustee.ptstrName =
        reinterpret_cast<LPWSTR>(reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid);
    TOKEN_DEFAULT_DACL granted{};
    if (::SetEntriesInAclW(1, &entry,
                           reinterpret_cast<const TOKEN_DEFAULT_DACL*>(current.data())->DefaultDacl,
                           &granted.DefaultDacl) != ERROR_SUCCESS)
        return false;
    const bool set =
        ::SetTokenInformation(token, TokenDefaultDacl, &granted, sizeof(granted)) != 0;
    ::LocalFree(granted.DefaultDacl);
    return set;
}

// This process's own token without its privileges and administrator group, at low integrity: the
// worker cannot write to the user's files, settings or other programs.
HANDLE restricted_token() {
    HANDLE raw = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(),
                            TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY |
                                TOKEN_ADJUST_DEFAULT, &raw))
        return nullptr;
    const OwnedHandle own(raw);
    HANDLE reduced = nullptr;
    if (!::CreateRestrictedToken(own.value, DISABLE_MAX_PRIVILEGE | LUA_TOKEN, 0, nullptr, 0,
                                 nullptr, 0, nullptr, &reduced))
        return nullptr;
    if (grant_own_user(reduced) && set_token_integrity(reduced, SECURITY_MANDATORY_LOW_RID))
        return reduced;
    ::CloseHandle(reduced);
    return nullptr;
}

// Only what the loader and the C runtime need: nothing a user or an agent put in the
// environment reaches a worker that reads somebody else's file.
std::wstring minimal_environment() {
    std::wstring block;
    // Windows keeps an environment block sorted by name.
    for (const wchar_t* name : {L"CHUDWARE_TEST_DECODE_DIR", L"CHUDWARE_TEST_DECODE_FAULT",
                                L"PATH", L"SystemRoot", L"TEMP", L"TMP"}) {
        const DWORD size = ::GetEnvironmentVariableW(name, nullptr, 0);
        if (!size) continue;
        std::wstring value(size, L'\0');
        value.resize(::GetEnvironmentVariableW(name, value.data(), size));
        block += std::wstring(name) + L"=" + value;
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

// Nobody else can open the file, and it goes with its last handle.
int anonymous_temp_file() {
    wchar_t directory[MAX_PATH + 1], name[MAX_PATH + 1];
    const DWORD length = ::GetTempPathW(MAX_PATH + 1, directory);
    if (!length || length > MAX_PATH || !::GetTempFileNameW(directory, L"chw", 0, name)) return -1;
    const HANDLE file = ::CreateFileW(name, GENERIC_READ | GENERIC_WRITE | DELETE, 0, nullptr,
                                      CREATE_ALWAYS,
                                      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        ::DeleteFileW(name);
        return -1;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(file), _O_BINARY);
    if (fd < 0) ::CloseHandle(file);
    return fd;
}

std::filesystem::path worker_executable() {
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(&worker_executable), &module))
        return {};
    std::wstring path(32768, L'\0');
    const DWORD length = ::GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return std::filesystem::path(path).parent_path() / L"chudware-shape-build-worker.exe";
}

// The handle denies writing, renaming and deleting, so the file that runs is the file verified.
// The manifest check runs once per process (about 8 ms, most of it authenticating the manifest,
// which every fillet paid); later fillets that open the same, unchanged file reuse it.
int open_verified_worker(const std::filesystem::path& worker) {
    OwnedHandle file(::CreateFileW(worker.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!file.valid() || !::GetFileInformationByHandle(file.value, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        !chudware::security::verifyInstalledManifestHandleOnce(worker, worker.filename().string(),
                                                               "worker", file.value).ok)
        return -1;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(file.value), _O_BINARY | _O_RDONLY);
    if (fd >= 0) file.value = nullptr;  // the descriptor owns it now
    return fd;
}

// A second handle to the descriptor's file that a child may inherit.
HANDLE inheritable(int fd) {
    HANDLE copy = nullptr;
    const HANDLE file = reinterpret_cast<HANDLE>(::_get_osfhandle(fd));
    if (file == INVALID_HANDLE_VALUE ||
        !::DuplicateHandle(::GetCurrentProcess(), file, ::GetCurrentProcess(), &copy, 0, TRUE,
                           DUPLICATE_SAME_ACCESS))
        return nullptr;
    return copy;
}

// The null device, as a handle that a child may inherit.
HANDLE null_output() {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    return ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

// A running worker and the job that ends it with this process.
struct StartedWorker {
    OwnedHandle job, process;
};

// Starts the worker with these inheritable handles as its standard input and output, in a job
// that ends it when `worker` or this process goes. False when it did not start.
bool start_worker(const std::filesystem::path& executable, const std::string& arguments,
                  const OwnedHandle& in, const OwnedHandle& out, bool restricted,
                  StartedWorker& worker) {
    OwnedHandle quiet(null_output());
    worker.job.value = ::CreateJobObjectW(nullptr, nullptr);
    const OwnedHandle& job = worker.job;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
    OwnedHandle token;
    if (restricted) {
        limits.BasicLimitInformation.LimitFlags |=
            JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.BasicLimitInformation.ActiveProcessLimit = 1;
        limits.ProcessMemoryLimit = static_cast<SIZE_T>(decode_memory_limit());
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                                 JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_GLOBALATOMS |
                                 JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                                 JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS |
                                 JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
        token.value = restricted_token();
        if (!token.valid() || !job.valid() ||
            !::SetInformationJobObject(job.value, JobObjectBasicUIRestrictions, &ui, sizeof(ui)))
            return false;
    }
    if (!in.valid() || !out.valid() || !quiet.valid() || !job.valid() ||
        !::SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits,
                                   sizeof(limits)))
        return false;

    // Only the three standard handles cross over, whatever else this process has inheritable. The
    // worker is created in the job: put there later, it stayed behind when this process ended first.
    SIZE_T size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::vector<unsigned char> storage(size);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!size || !::InitializeProcThreadAttributeList(attributes, 2, 0, &size)) return false;
    struct Attributes {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~Attributes() { ::DeleteProcThreadAttributeList(list); }
    } const held{attributes};
    HANDLE handles[] = {in.value, out.value, quiet.value};
    if (!::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
                                     sizeof(handles), nullptr, nullptr) ||
        !::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                     &worker.job.value, sizeof(worker.job.value), nullptr, nullptr))
        return false;

    std::wstring command = L"\"" + executable.wstring() + L"\" ";
    command.append(arguments.begin(), arguments.end());  // digits and one option: nothing to quote
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = in.value;
    startup.StartupInfo.hStdOutput = out.value;
    startup.StartupInfo.hStdError = quiet.value;
    startup.lpAttributeList = attributes;
    PROCESS_INFORMATION started{};
    const DWORD creation = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
    std::wstring environment;
    if (restricted) environment = minimal_environment();
    const BOOL created = restricted
        ? ::CreateProcessAsUserW(token.value, executable.c_str(), command.data(), nullptr, nullptr,
                                 TRUE, creation | CREATE_UNICODE_ENVIRONMENT, environment.data(),
                                 nullptr, &startup.StartupInfo, &started)
        : ::CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, creation,
                           nullptr, nullptr, &startup.StartupInfo, &started);
    if (!created) return false;
    worker.process.value = started.hProcess;
    ::CloseHandle(started.hThread);
    return true;
}

// How the worker ended; the deadline ends one that is still running.
WorkerExit finish_worker(const StartedWorker& worker,
                         std::chrono::steady_clock::time_point deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now()).count();
    const DWORD wait = static_cast<DWORD>(std::clamp<long long>(left + 1, 0, 0x7fffffff));
    if (::WaitForSingleObject(worker.process.value, wait) != WAIT_OBJECT_0) {
        ::TerminateJobObject(worker.job.value, 1);
        ::WaitForSingleObject(worker.process.value, INFINITE);
        return {WorkerEnd::timed_out, 0};
    }
    DWORD code = 0;
    if (!::GetExitCodeProcess(worker.process.value, &code)) return {};
    // The loader's refusals: a library is missing, unusable or too old, or failed to start.
    constexpr DWORD kLoaderRefusals[] = {0xC0000135u, 0xC000007Bu, 0xC0000139u, 0xC0000142u};
    if (std::find(std::begin(kLoaderRefusals), std::end(kLoaderRefusals), code) !=
        std::end(kLoaderRefusals))
        return {};
    return {code > 255 ? WorkerEnd::crashed : WorkerEnd::exited, static_cast<int>(code & 0xffu)};
}

// Starting a worker takes longer than a small fillet does (60 of 110 ms). So each fillet has the
// next worker started in the background, and that one waits for its job. It still takes only one.
constexpr const char* kWaitCommand = "--wait-v1";
constexpr std::size_t kJobMessage = 256;

struct WaitingWorker {
    std::filesystem::path executable;
    std::wstring environment;  // it was started with
    StartedWorker process;
    OwnedHandle job;  // where it reads its job from
};
std::mutex g_waiting_mutex;
std::unique_ptr<WaitingWorker> g_waiting;  // the one worker that waits, if any
bool g_waiting_starts = false;

std::wstring current_environment() {
    wchar_t* const block = ::GetEnvironmentStringsW();
    if (!block) return {};
    const wchar_t* end = block;
    while (*end) end += std::wcslen(end) + 1;
    std::wstring copy(static_cast<const wchar_t*>(block), end);
    ::FreeEnvironmentStringsW(block);
    return copy;
}

std::unique_ptr<WaitingWorker> start_waiting_worker(const std::filesystem::path& executable) {
    auto next = std::make_unique<WaitingWorker>();
    next->executable = executable;
    next->environment = current_environment();
    struct Pinned {
        int fd;
        ~Pinned() { if (fd >= 0) fd_close(fd); }
    } const verified{open_verified_worker(executable)};
    OwnedHandle in, out(null_output());
    if (verified.fd < 0 || !::CreatePipe(&in.value, &next->job.value, nullptr, 0) ||
        !::SetHandleInformation(in.value, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) ||
        !start_worker(executable, kWaitCommand, in, out, /*restricted=*/false, next->process))
        return nullptr;
    return next;
}

void prepare_next_worker(const std::filesystem::path& executable) {
    auto path = std::make_unique<std::filesystem::path>(executable);
    {
        const std::lock_guard<std::mutex> lock(g_waiting_mutex);
        if (g_waiting || g_waiting_starts) return;
        g_waiting_starts = true;
    }
    const auto start = [](PTP_CALLBACK_INSTANCE, void* context) {
        const std::unique_ptr<std::filesystem::path> path(
            static_cast<std::filesystem::path*>(context));
        std::unique_ptr<WaitingWorker> next;
        try {
            next = start_waiting_worker(*path);
        } catch (...) {
        }
        const std::lock_guard<std::mutex> lock(g_waiting_mutex);
        g_waiting = std::move(next);
        g_waiting_starts = false;
    };
    HMODULE engine = nullptr;  // stays loaded while the callback runs
    TP_CALLBACK_ENVIRON environment;
    ::InitializeThreadpoolEnvironment(&environment);
    if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                 GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                             reinterpret_cast<LPCWSTR>(&g_waiting_mutex), &engine))
        ::SetThreadpoolCallbackLibrary(&environment, engine);
    if (::TrySubmitThreadpoolCallback(start, path.get(), &environment)) {
        (void)path.release();
    } else {
        const std::lock_guard<std::mutex> lock(g_waiting_mutex);
        g_waiting_starts = false;
    }
}

// The waiting worker if it does a job exactly as a new one would: it was started from the same
// file, with the environment this process has now.
std::unique_ptr<WaitingWorker> take_waiting_worker(const std::filesystem::path& executable) {
    std::unique_ptr<WaitingWorker> worker;
    {
        const std::lock_guard<std::mutex> lock(g_waiting_mutex);
        worker = std::move(g_waiting);
    }
    if (worker && (worker->executable != executable ||
                   worker->environment != current_environment()))
        worker.reset();
    return worker;
}

// Hands the job over. Nothing when the worker has not taken it, so that a new one can.
std::optional<WorkerExit> run_on_waiting_worker(const WaitingWorker& worker,
                                                const std::string& arguments, int input, int output,
                                                std::chrono::steady_clock::time_point deadline) {
    std::ostringstream job;
    job.imbue(std::locale::classic());
    for (const int fd : {input, output}) {
        HANDLE copy = nullptr;  // valid in the worker, and closed with it
        if (!::DuplicateHandle(::GetCurrentProcess(),
                               reinterpret_cast<HANDLE>(::_get_osfhandle(fd)),
                               worker.process.process.value, &copy, 0, FALSE,
                               DUPLICATE_SAME_ACCESS))
            return std::nullopt;
        job << reinterpret_cast<std::uintptr_t>(copy) << ' ';
    }
    job << arguments;
    std::string message = job.str();
    if (message.size() >= kJobMessage) return std::nullopt;
    message.resize(kJobMessage, '\0');
    DWORD written = 0;
    if (!::WriteFile(worker.job.value, message.data(), static_cast<DWORD>(message.size()),
                     &written, nullptr) || written != message.size())
        return std::nullopt;
    const WorkerExit ended = finish_worker(worker.process, deadline);
    if (ended.end == WorkerEnd::exited && ended.code == static_cast<int>(ExecExit::not_served))
        return std::nullopt;
    return ended;
}

// Runs the worker with the request on its standard input and the answer file as its standard
// output, in a job that ends it at the deadline and also if this process ends first.
WorkerExit run_worker_process(const std::filesystem::path& executable, int,
                              const std::array<std::string, 6>& args, int input, int output,
                              std::chrono::steady_clock::time_point deadline, bool restricted) {
    std::string arguments;
    for (const std::string& arg : args) arguments += (arguments.empty() ? "" : " ") + arg;
    if (!restricted) {
        const std::unique_ptr<WaitingWorker> waiting = take_waiting_worker(executable);
        prepare_next_worker(executable);
        if (waiting)
            if (const auto ended =
                    run_on_waiting_worker(*waiting, arguments, input, output, deadline))
                return *ended;
    }
    const OwnedHandle in(inheritable(input)), out(inheritable(output));
    StartedWorker worker;
    if (!start_worker(executable, arguments, in, out, restricted, worker)) return {};
    return finish_worker(worker, deadline);
}
#else
int anonymous_temp_file() {
    std::string path;
    if (const char* tmpdir = std::getenv("TMPDIR"); tmpdir && *tmpdir) {
        path = tmpdir;
        if (path.back() != '/') path.push_back('/');
    } else {
        path = "/tmp/";
    }
    path += "chudware-shape-worker-XXXXXX";
    std::vector<char> writable(path.begin(), path.end());
    writable.push_back('\0');
#if defined(__linux__)
    const int fd = ::mkostemp(writable.data(), O_CLOEXEC);
#else
    const int fd = ::mkstemp(writable.data());
#endif
    if (fd < 0) return -1;
    if (::unlink(writable.data()) != 0) {
        ::close(fd);
        return -1;
    }
#if !defined(__linux__)
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        ::close(fd);
        return -1;
    }
#endif
    if (fd >= 5) return fd;
    // Reserve the worker's fd 3 and 4 as destinations, never as sources of
    // another dup2 action.
    const int safe = ::fcntl(fd, F_DUPFD_CLOEXEC, 5);
    ::close(fd);
    return safe;
}

#if defined(CHUDWARE_WORKER_POST_EXEC_CLOSE)
// Some POSIX spawn implementations lack a close-from action. In that case
// the fresh executable closes every other descriptor before doing any work.
bool close_worker_descriptors() {
#if defined(__linux__) && defined(SYS_close_range)
    if (::syscall(SYS_close_range, 5u, ~0u, 0u) == 0) return true;
#endif
    for (const char* directory : {"/proc/self/fd", "/dev/fd"}) {
        DIR* dir = ::opendir(directory);
        if (!dir) continue;
        bool complete = true;
        for (;;) {
            errno = 0;
            const dirent* entry = ::readdir(dir);
            if (!entry) {
                complete = errno == 0;
                break;
            }
            int fd = -1;
            const char* end = entry->d_name + std::strlen(entry->d_name);
            const auto parsed = std::from_chars(entry->d_name, end, fd);
            if (parsed.ec == std::errc{} && parsed.ptr == end &&
                fd >= 5 && fd != ::dirfd(dir)) ::close(fd);
        }
        ::closedir(dir);
        return complete;
    }
    const long limit = ::sysconf(_SC_OPEN_MAX);
    if (limit < 0 || limit > std::numeric_limits<int>::max()) return false;
    for (int fd = 5; fd < limit; ++fd) ::close(fd);
    return true;
}
#endif

std::filesystem::path worker_executable() {
#if defined(__linux__)
    const std::string mapped = chudware::platform::mappedModulePath(
        reinterpret_cast<const void*>(&worker_executable));
    if (!mapped.empty())
        return std::filesystem::path(mapped).parent_path() / "chudware-shape-build-worker";
#endif
    Dl_info info{};
    if (!::dladdr(reinterpret_cast<const void*>(&worker_executable), &info) ||
        !info.dli_fname || !*info.dli_fname) return {};
    std::filesystem::path module(info.dli_fname);
#if defined(__linux__)
    if (module.string().rfind("/proc/self/fd/", 0) == 0) return {};
#endif
    std::error_code error;
    auto resolved = std::filesystem::canonical(module, error);
    if (error) {
        // dladdr may report argv[0] for a statically linked test executable.
        // Do not substitute the Python/GUI executable for a missing shared library.
        const std::filesystem::path executable = chudware::platform::executablePath();
        if (executable.empty() || module.filename() != executable.filename()) return {};
        resolved = executable;
    }
    return resolved.parent_path() / "chudware-shape-build-worker";
}

int open_verified_worker(const std::filesystem::path& worker) {
    const int opened = ::open(worker.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (opened < 0) return -1;
    // The Linux spawn action reserves fd 5 for exec; keep all sources above it.
    int fd = opened;
    if (fd < 6) {
        fd = ::fcntl(opened, F_DUPFD_CLOEXEC, 6);
        ::close(opened);
        if (fd < 0) return -1;
    }
    try {
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            ::close(fd);
            return -1;
        }
        std::filesystem::path anchor = worker;
#if defined(__linux__)
        // installedPayloadRoot recognizes the signed Linux usr/bin layout.
        // Derive that anchor from the mapped engine directory, never /usr/bin/python.
        const auto directory = worker.parent_path();
        if (directory.filename() == "lib" && directory.parent_path().filename() == "usr")
            anchor = directory.parent_path() / "bin" / "chudware-hostd";
#endif
        std::string relative;
#if defined(CHUDWARE_DEVELOPER_BUILD)
        relative = worker.filename().string();
#else
        const auto root = chudware::security::installedPayloadRoot(anchor);
        std::error_code error;
        relative = std::filesystem::relative(worker, root, error).generic_string();
        if (root.empty() || error || relative.empty() || relative == "." ||
            relative == ".." || relative.rfind("../", 0) == 0) {
            ::close(fd);
            return -1;
        }
#endif
        if (!chudware::security::verifyInstalledManifestFd(anchor, relative, "worker", fd).ok) {
            ::close(fd);
            return -1;
        }
        return fd;
    } catch (...) {
        ::close(fd);
        return -1;
    }
}

// Runs the worker in its own process group with the request and answer files as fds 3 and 4,
// and ends the group at the deadline.
WorkerExit run_worker_process(const std::filesystem::path& executable, int verified,
                              std::array<std::string, 6> args, int input, int output,
                              std::chrono::steady_clock::time_point deadline, bool restricted) {
    std::string name = executable.string();
    std::array<char*, 8> argv{name.data()};
    for (std::size_t i = 0; i < args.size(); ++i) argv[i + 1] = args[i].data();

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    if (::posix_spawn_file_actions_init(&actions) != 0) return {};
    if (::posix_spawnattr_init(&attributes) != 0) {
        ::posix_spawn_file_actions_destroy(&actions);
        return {};
    }
    int error = ::posix_spawn_file_actions_adddup2(&actions, input, kWorkerInput);
    if (!error) error = ::posix_spawn_file_actions_adddup2(&actions, output, kWorkerOutput);
#if defined(__linux__)
    // Execute the same inode that passed manifest verification, even if
    // another process replaces the installed pathname during this search.
    if (!error) error = ::posix_spawn_file_actions_adddup2(&actions, verified,
                                                            kWorkerExecutable);
#endif
    short spawn_flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF |
                        POSIX_SPAWN_SETSIGMASK;
    // Use close-from before exec when available; other POSIX workers
    // close inherited descriptors immediately after exec.
#if defined(__linux__) && defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 34)
    if (!error) error = ::posix_spawn_file_actions_addclosefrom_np(&actions, 6);
#endif
#elif defined(__APPLE__) && defined(POSIX_SPAWN_CLOEXEC_DEFAULT)
    spawn_flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    sigset_t defaults, mask;
    sigemptyset(&defaults);
    sigemptyset(&mask);
    for (const int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGPIPE})
        sigaddset(&defaults, sig);
    if (!error) error = ::posix_spawnattr_setflags(&attributes, spawn_flags);
    if (!error) error = ::posix_spawnattr_setpgroup(&attributes, 0);
    if (!error) error = ::posix_spawnattr_setsigdefault(&attributes, &defaults);
    if (!error) error = ::posix_spawnattr_setsigmask(&attributes, &mask);
    pid_t pid = -1;
#if defined(__APPLE__)
    char** environment = *_NSGetEnviron();
#else
    char** environment = environ;
#endif
    // The worker takes the rest of its restrictions itself, before it reads anything.
    std::vector<std::string> kept;
    std::vector<char*> kept_pointers;
    if (restricted) {
        for (const char* variable : {"CHUDWARE_TEST_DECODE_DIR", "CHUDWARE_TEST_DECODE_FAULT", "HOME",
                                     "LANG", "LC_ALL", "LD_LIBRARY_PATH", "PATH", "TMPDIR"})
            if (const char* value = std::getenv(variable))
                kept.push_back(std::string(variable) + "=" + value);
        for (std::string& entry : kept) kept_pointers.push_back(entry.data());
        kept_pointers.push_back(nullptr);
        environment = kept_pointers.data();
    }
#if defined(__linux__)
    const char* spawn_path = "/proc/self/fd/5";
#else
    const char* spawn_path = name.c_str();
#endif
    if (!error)
        error = ::posix_spawn(&pid, spawn_path, &actions, &attributes,
                              argv.data(), environment);
    ::posix_spawnattr_destroy(&attributes);
    ::posix_spawn_file_actions_destroy(&actions);
    if (error) return {};

    int status = 0;
    ChildWaiter waiter(pid);
    for (;;) {
        const pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid) break;
        if (got < 0 && errno != EINTR) {
            // A SIGCHLD handler may already have reaped it: do not signal a reused PID.
            return {};
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            return {WorkerEnd::timed_out, 0};
        }
        waiter.pause(deadline);
    }
    if (WIFSIGNALED(status)) return {WorkerEnd::crashed, 0};
    if (!WIFEXITED(status) || WEXITSTATUS(status) == 127) return {};
    return {WorkerEnd::exited, WEXITSTATUS(status)};
}
#endif

std::uint64_t double_bits(double value) {
    std::uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value));
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

double bits_double(std::uint64_t bits) {
    double value = 0;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

long own_pid() {
#if defined(_WIN32)
    return static_cast<long>(::GetCurrentProcessId());
#else
    return static_cast<long>(::getpid());
#endif
}

std::int64_t deadline_ns(std::chrono::steady_clock::time_point deadline) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        deadline.time_since_epoch()).count();
}

struct WorkerReply {
    ShapeBuildFailure failure = ShapeBuildFailure::unavailable;
    std::string sidecar;
};

// Run one job and read its answer: the sidecar, then on success what `read_result` takes from
// the stream (it throws, or leaves the stream failed, on a bad one). A `restricted` job reads
// somebody else's data, so an answer that does not parse counts as a crash of the worker.
WorkerReply run_worker_job(const std::filesystem::path& worker, int worker_fd,
                           const std::array<std::string, 6>& args, int input,
                           std::chrono::steady_clock::time_point deadline, bool restricted,
                           const std::function<void(std::istream&)>& read_result) {
    using Failure = ShapeBuildFailure;
    const auto expired = [&] { return std::chrono::steady_clock::now() >= deadline; };
    const Failure broken = restricted ? Failure::crash : Failure::unavailable;
    struct Output {
        int fd;
        ~Output() { if (fd >= 0) fd_close(fd); }
    } const output{anonymous_temp_file()};
    if (output.fd < 0) return {};
    try {
        const WorkerExit ended =
            run_worker_process(worker, worker_fd, args, input, output.fd, deadline, restricted);
        if (ended.end == WorkerEnd::timed_out || expired()) return {Failure::timed_out, {}};
        if (ended.end == WorkerEnd::unavailable) return {};
        if (ended.end == WorkerEnd::crashed) return {Failure::crash, {}};
        if (ended.code == static_cast<int>(ExecExit::unavailable)) return {};
        if (ended.code == static_cast<int>(ExecExit::timed_out)) return {Failure::timed_out, {}};
        const bool construction = ended.code == static_cast<int>(ExecExit::construction);
        if (ended.code != static_cast<int>(ExecExit::success) && !construction)
            return {Failure::crash, {}};
        if (fd_seek(output.fd, 0, SEEK_SET) < 0) return {broken, {}};
        FdInputBuffer buffer(output.fd);
        std::istream in(&buffer);
        in.imbue(std::locale::classic());
        std::uint64_t length = 0;
        in.read(reinterpret_cast<char*>(&length), sizeof(length));
        const std::int64_t size = fd_size(output.fd);
        if (!in || size < static_cast<std::int64_t>(sizeof(length)) ||
            length > static_cast<std::uint64_t>(size) - sizeof(length) ||
            length > (std::uint64_t{1} << 32) ||
            length > std::numeric_limits<std::size_t>::max() ||
            length > static_cast<std::uint64_t>(std::numeric_limits<std::streamsize>::max()))
            return {broken, {}};
        std::string received(static_cast<std::size_t>(length), '\0');
        in.read(received.data(), static_cast<std::streamsize>(length));
        if (in && !construction) read_result(in);
        if (!in || buffer.failed()) return {broken, {}};
        if (expired()) return {Failure::timed_out, {}};
        return {construction ? Failure::construction : Failure::none, std::move(received)};
    } catch (...) {
        return {expired() ? Failure::timed_out : broken, {}};
    }
}

template <class Integer>
bool parse_integer(const char* text, Integer& value, int base = 10) {
    if (!text || !*text) return false;
    const char* end = text + std::strlen(text);
    const auto parsed = std::from_chars(text, end, value, base);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

}  // namespace
#endif

bool shape_worker_waiting() {
#if defined(_WIN32)
    const std::lock_guard<std::mutex> lock(g_waiting_mutex);
    return g_waiting != nullptr;
#else
    return false;
#endif
}

bool strict_shape_isolation_enabled() {
#if defined(_WIN32)
    // A build tree or an installation from before the worker existed on Windows has none; its
    // fillets are built in this process. One that is there but cannot be trusted or started
    // fails the request instead.
    static const bool installed = [] {
        const std::filesystem::path worker = worker_executable();
        return !worker.empty() && ::GetFileAttributesW(worker.c_str()) != INVALID_FILE_ATTRIBUTES;
    }();
    return installed && !g_bounded_task && shape_isolation_enabled();
#elif defined(CHUDWARE_SHAPE_WORKER)
    return !g_bounded_task && shape_isolation_enabled();
#else
    return false;
#endif
}

ShapeBuildExecSession::ShapeBuildExecSession(const TopoDS_Shape& input,
                                             const std::vector<ShapeWorkerEdge>& edges) {
#if defined(CHUDWARE_SHAPE_WORKER)
    int fd = -1, pinned = -1;
    try {
        worker_path_ = worker_executable();
        if (worker_path_.empty() || input.IsNull() ||
            (pinned = open_verified_worker(worker_path_)) < 0) return;
        if ((fd = anonymous_temp_file()) < 0) {
            fd_close(pinned);
            return;
        }
        FdOutputBuffer buffer(fd);
        std::ostream out(&buffer);
        out.imbue(std::locale::classic());
        BinTools::Write(input, out);
        const std::uint64_t count = edges.size();
        out.write(reinterpret_cast<const char*>(&count), sizeof(count));
        for (const auto& edge : edges) {
            out.write(reinterpret_cast<const char*>(&edge.index), sizeof(edge.index));
            out.write(reinterpret_cast<const char*>(&edge.orientation), sizeof(edge.orientation));
        }
        out.flush();
        if (!out || fd_seek(fd, 0, SEEK_SET) < 0) {
            fd_close(fd);
            fd_close(pinned);
            return;
        }
        input_fd_ = fd;
        worker_fd_ = pinned;
    } catch (...) {
        if (fd >= 0) fd_close(fd);
        if (pinned >= 0) fd_close(pinned);
    }
#else
    (void)input;
    (void)edges;
#endif
}

ShapeBuildExecSession::~ShapeBuildExecSession() {
#if defined(CHUDWARE_SHAPE_WORKER)
    if (input_fd_ >= 0) fd_close(input_fd_);
    if (worker_fd_ >= 0) fd_close(worker_fd_);
#endif
}

IsolatedShapeResult ShapeBuildExecSession::run(const FilletWorkerParameters& parameters,
                                                std::string& sidecar) {
    sidecar.clear();
#if defined(CHUDWARE_SHAPE_WORKER)
    using Failure = ShapeBuildFailure;
    if (std::chrono::steady_clock::now() >= parameters.deadline)
        return {false, {}, Failure::timed_out};
    if (input_fd_ < 0 || worker_fd_ < 0 || fd_seek(input_fd_, 0, SEEK_SET) < 0) return {};

    const unsigned flags = (parameters.variable ? 1u : 0u) |
                           (parameters.unequal_requested ? 2u : 0u) |
                           (parameters.recording ? 4u : 0u) |
                           (parameters.document_validation ? 8u : 0u) |
                           ((parameters.runoff & 3u) << 4) |
                           ((parameters.sweep & 3u) << 6) |
                           (parameters.self_check ? 256u : 0u);
    const std::array<std::string, 6> args{
        "--fillet-v1", std::to_string(double_bits(parameters.radius)),
        std::to_string(double_bits(parameters.radius2)), std::to_string(flags),
        std::to_string(deadline_ns(parameters.deadline)), std::to_string(own_pid())};
    TopoDS_Shape shape;
    WorkerReply reply = run_worker_job(worker_path_, worker_fd_, args, input_fd_,
                                       parameters.deadline, /*restricted=*/false,
                                       [&](std::istream& in) {
                                           BinTools::Read(shape, in);
                                           if (shape.IsNull())
                                               in.setstate(std::ios::failbit);
                                       });
    if (reply.failure == Failure::none || reply.failure == Failure::construction)
        sidecar = std::move(reply.sidecar);
    if (reply.failure != Failure::none) return {false, {}, reply.failure};
    return {true, std::move(shape), Failure::none};
#else
    (void)parameters;
    return {};
#endif
}

#if defined(CHUDWARE_SHAPE_WORKER)
namespace {

struct WorkerStreams {
    int request = -1;
    int answer = -1;
};

// What every job does first: find the request and answer files, end with the parent, and hold
// nothing else that was open in it.
bool enter_worker(long parent, WorkerStreams& streams) {
#if defined(_WIN32)
    (void)parent;
    // The parent's job object ends this process with the parent. The request and the answer
    // file are the standard streams; move them away so that nothing a library prints can land
    // in the answer, and fail quietly instead of showing a crash dialog.
    // A worker that waited for its job got both files with the job instead.
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    ::_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    if (streams.request < 0) {
        streams.request = ::_dup(0);
        streams.answer = ::_dup(1);
    }
    return streams.request >= 0 && streams.answer >= 0 &&
           ::_setmode(streams.request, _O_BINARY) >= 0 &&
           ::_setmode(streams.answer, _O_BINARY) >= 0 && ::_dup2(2, 1) == 0;
#else
    if (::getppid() != parent) return false;
    streams = {kWorkerInput, kWorkerOutput};
#if defined(__linux__)
    // The process group was established atomically by posix_spawn.
    chudware::platform::guardParentDeath(parent);
#else
    // Darwin's guardParentDeath forks a babysitter. Do not fork again before
    // geometry: a fresh worker can monitor its owning process without cloning
    // any library locks.
    try {
        std::thread([parent] {
            while (::getppid() == parent)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            ::_exit(static_cast<int>(ExecExit::unavailable));
        }).detach();
    } catch (...) {
        return false;
    }
#endif
#if defined(CHUDWARE_WORKER_POST_EXEC_CLOSE)
    if (!close_worker_descriptors()) return false;
#endif
    return true;
#endif
}

#if defined(_WIN32)
// Waits for the job of a worker that was started ahead of it: the two files and the command line
// it would have been started with. False when none came in a minute or the parent let it go.
bool await_job(std::array<char, kJobMessage>& message, std::array<char*, 7>& argv,
               WorkerStreams& streams) {
    static std::atomic<bool> settled{false};
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::minutes(1));
        if (!settled.exchange(true))
            ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(ExecExit::not_served));
    }).detach();
    DWORD size = 0;
    if (!::ReadFile(::GetStdHandle(STD_INPUT_HANDLE), message.data(),
                    static_cast<DWORD>(message.size()), &size, nullptr) ||
        size != message.size() || message.back() != '\0' || settled.exchange(true))
        return false;
    std::vector<char*> words;
    for (char* at = message.data(); *at;) {
        words.push_back(at);
        at += std::strcspn(at, " ");
        if (*at) *at++ = '\0';
    }
    std::uintptr_t request = 0, answer = 0;
    if (words.size() != argv.size() + 1 || !parse_integer(words[0], request) ||
        !parse_integer(words[1], answer))
        return false;
    streams.request = ::_open_osfhandle(static_cast<intptr_t>(request), _O_BINARY);
    streams.answer = ::_open_osfhandle(static_cast<intptr_t>(answer), _O_BINARY);
    std::copy(words.begin() + 2, words.end(), argv.begin() + 1);
    return streams.request >= 0 && streams.answer >= 0;
}
#endif

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
// Memory, threads, reading and the two files already open. No other process, no network, no
// new or changed file; everything unlisted fails with EPERM, which libc and OCCT treat as an
// ordinary error. clone3 answers ENOSYS so that libc uses clone, whose flags can be checked.
bool install_decode_filter() {
    std::vector<sock_filter> code;
    const auto load = [&](std::size_t offset) {
        code.push_back(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, static_cast<std::uint32_t>(offset)));
    };
    const auto answer = [&](std::uint32_t action) {
        code.push_back(BPF_STMT(BPF_RET | BPF_K, action));
    };
    const auto low_word = [](int argument) { return offsetof(seccomp_data, args) +
                                                    static_cast<std::size_t>(argument) * 8; };
    constexpr std::uint32_t refuse = SECCOMP_RET_ERRNO | EPERM;
    load(offsetof(seccomp_data, arch));
#if defined(__x86_64__)
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0));
#else
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0));
#endif
    answer(SECCOMP_RET_KILL_PROCESS);
    load(offsetof(seccomp_data, nr));
#if defined(__NR_clone3)
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone3, 0, 1));
    answer(SECCOMP_RET_ERRNO | ENOSYS);
#endif
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_clone, 0, 4));
    load(low_word(0));
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 0, 1));
    answer(SECCOMP_RET_ALLOW);
    answer(refuse);
    // Opening is for reading only.
    constexpr std::uint32_t writes = O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND;
    const auto open_for_reading = [&](std::uint32_t number, int flags) {
        code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, number, 0, 4));
        load(low_word(flags));
        code.push_back(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, writes, 0, 1));
        answer(refuse);
        answer(SECCOMP_RET_ALLOW);
    };
    open_for_reading(__NR_openat, 2);
#if defined(__NR_open)
    open_for_reading(__NR_open, 1);
#endif
    // Signals reach this process alone.
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_tgkill, 0, 4));
    load(low_word(0));
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(::getpid()),
                            1, 0));
    answer(refuse);
    answer(SECCOMP_RET_ALLOW);
    // libc asks for its stack limit through prlimit64; a new limit (a non-null pointer) is refused.
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_prlimit64, 0, 6));
    load(low_word(2));
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 3));
    load(low_word(2) + 4);
    code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0, 0, 1));
    answer(SECCOMP_RET_ALLOW);
    answer(refuse);
    for (const long number : {
             __NR_read, __NR_write, __NR_readv, __NR_writev, __NR_pread64, __NR_lseek,
             __NR_close, __NR_fstat, __NR_newfstatat, __NR_faccessat, __NR_readlinkat,
             __NR_getcwd, __NR_getdents64, __NR_fcntl, __NR_dup,
#if defined(__NR_statx)
             __NR_statx,
#endif
#if defined(__NR_stat)
             __NR_stat, __NR_lstat, __NR_access, __NR_readlink, __NR_getrlimit,
#endif
#if defined(__NR_time)
             __NR_time, __NR_arch_prctl,
#endif
#if defined(__NR_rseq)
             __NR_rseq,
#endif
             __NR_mmap, __NR_mprotect, __NR_munmap, __NR_mremap, __NR_madvise, __NR_brk,
             __NR_futex, __NR_set_robust_list, __NR_set_tid_address, __NR_sched_yield,
             __NR_sched_getaffinity, __NR_getpid, __NR_gettid, __NR_getppid, __NR_getuid,
             __NR_geteuid, __NR_getgid, __NR_getegid, __NR_getrusage,
             __NR_sysinfo, __NR_uname, __NR_times, __NR_clock_gettime, __NR_clock_getres,
             __NR_clock_nanosleep, __NR_nanosleep, __NR_gettimeofday, __NR_getrandom,
             __NR_rt_sigaction, __NR_rt_sigprocmask, __NR_rt_sigreturn, __NR_sigaltstack,
             __NR_restart_syscall, __NR_exit, __NR_exit_group}) {
        code.push_back(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<std::uint32_t>(number),
                                0, 1));
        answer(SECCOMP_RET_ALLOW);
    }
    answer(refuse);
    sock_fprog program{static_cast<unsigned short>(code.size()), code.data()};
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
           ::syscall(__NR_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC,
                     &program) == 0;
}
#endif

// Give up what a decode does not need, before reading a byte of the request.
bool restrict_decode_worker() {
#if defined(_WIN32)
    // The parent started this process at low integrity in a job; drop the rest of the way now
    // that the libraries are loaded.
    HANDLE raw = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_DEFAULT | TOKEN_QUERY, &raw))
        return false;
    const OwnedHandle token(raw);
    return set_token_integrity(token.value, SECURITY_MANDATORY_UNTRUSTED_RID);
#else
    const rlimit none{0, 0};
    const rlimit memory{static_cast<rlim_t>(decode_memory_limit()),
                        static_cast<rlim_t>(decode_memory_limit())};
    if (::setrlimit(RLIMIT_CORE, &none) != 0 || ::setrlimit(RLIMIT_DATA, &memory) != 0)
        return false;
#if defined(__linux__)
#if defined(__x86_64__) || defined(__aarch64__)
    return install_decode_filter();
#else
    return ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0;
#endif
#else
    return true;
#endif
#endif
}

#if !defined(_WIN32)
std::string descriptor_path(int fd) {
#if defined(__linux__)
    return "/proc/self/fd/" + std::to_string(fd);
#else
    return "/dev/fd/" + std::to_string(fd);
#endif
}
#endif

}  // namespace
#endif

int shape_build_worker_main(int argc, char** argv, const ShapeWorkerBuild& build) {
#if defined(CHUDWARE_SHAPE_WORKER)
    constexpr int unavailable = static_cast<int>(ExecExit::unavailable);
    constexpr int timed_out = static_cast<int>(ExecExit::timed_out);
    WorkerStreams streams;
#if defined(_WIN32)
    std::array<char, kJobMessage> message{};
    std::array<char*, 7> job{argv[0]};
    if (argc == 2 && std::strcmp(argv[1], kWaitCommand) == 0) {
        if (!await_job(message, job, streams)) return static_cast<int>(ExecExit::not_served);
        argc = static_cast<int>(job.size());
        argv = job.data();
    }
#endif
    if (argc != 7 || std::strcmp(argv[1], "--fillet-v1") != 0 || !build) return unavailable;
#if defined(__linux__)
    // The parent keeps its verified fd for subsequent probes; this duplicate
    // was needed only to resolve /proc/self/fd/5 during exec.
    ::close(kWorkerExecutable);
#endif
    std::uint64_t first_bits = 0, second_bits = 0;
    unsigned flags = 0;
    std::int64_t deadline_ns = 0;
    long parent = 0;
    if (!parse_integer(argv[2], first_bits) || !parse_integer(argv[3], second_bits) ||
        !parse_integer(argv[4], flags) || !parse_integer(argv[5], deadline_ns) ||
        !parse_integer(argv[6], parent) || (flags & ~511u) != 0 ||
        ((flags & 2u) && !(flags & 1u)) || ((flags & 256u) && flags != 256u) || parent <= 1)
        return unavailable;
    if (!enter_worker(parent, streams)) return unavailable;
    const int request = streams.request, answer = streams.answer;
    FilletWorkerParameters parameters;
    parameters.radius = bits_double(first_bits);
    parameters.radius2 = bits_double(second_bits);
    parameters.variable = (flags & 1u) != 0;
    parameters.unequal_requested = (flags & 2u) != 0;
    parameters.recording = (flags & 4u) != 0;
    parameters.document_validation = (flags & 8u) != 0;
    parameters.runoff = (flags >> 4) & 3u;
    parameters.sweep = (flags >> 6) & 3u;
    parameters.self_check = (flags & 256u) != 0;
    parameters.deadline = std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(deadline_ns)));
    if (!std::isfinite(parameters.radius) ||
        (parameters.variable && !std::isfinite(parameters.radius2))) return unavailable;

    if (std::chrono::steady_clock::now() >= parameters.deadline) return timed_out;
    if (const char* fault = std::getenv("CHUDWARE_TEST_BLEND_SIGSEGV");
        fault && fault[0] == '1') ::raise(SIGSEGV);
    try {
        if (fd_seek(request, 0, SEEK_SET) < 0 ||
            fd_seek(answer, 0, SEEK_SET) < 0) return unavailable;
        FdInputBuffer input_buffer(request);
        std::istream input(&input_buffer);
        input.imbue(std::locale::classic());
        TopoDS_Shape source;
        BinTools::Read(source, input);
        if (input_buffer.failed() || source.IsNull()) return unavailable;
        std::uint64_t count = 0;
        input.read(reinterpret_cast<char*>(&count), sizeof(count));
        const auto position = input.tellg();
        const std::int64_t size = fd_size(request);
        const std::int64_t read = static_cast<std::int64_t>(position);
        if (!input || read < 0 || size < read ||
            count > static_cast<std::uint64_t>(size - read) / (sizeof(std::uint32_t) * 2) ||
            count > std::numeric_limits<std::size_t>::max()) return unavailable;
        std::vector<ShapeWorkerEdge> edges(static_cast<std::size_t>(count));
        for (auto& edge : edges) {
            input.read(reinterpret_cast<char*>(&edge.index), sizeof(edge.index));
            input.read(reinterpret_cast<char*>(&edge.orientation), sizeof(edge.orientation));
            if (!input || edge.index == 0 || edge.orientation > 3) return unavailable;
        }
        g_bounded_task = true;
        std::string sidecar;
        IsolatedShapeResult result;
        try {
            result = build(source, edges, parameters, sidecar);
        } catch (...) {
            result = {false, {}, ShapeBuildFailure::construction};
            sidecar.clear();
        }
        if (std::chrono::steady_clock::now() >= parameters.deadline) return timed_out;
        if (!result.ok && result.failure == ShapeBuildFailure::timed_out) return timed_out;
        if ((result.ok && (result.failure != ShapeBuildFailure::none || result.shape.IsNull())) ||
            (!result.ok && result.failure != ShapeBuildFailure::construction)) return unavailable;

        FdOutputBuffer output_buffer(answer);
        std::ostream output(&output_buffer);
        output.imbue(std::locale::classic());
        const std::uint64_t length = sidecar.size();
        output.write(reinterpret_cast<const char*>(&length), sizeof(length));
        output.write(sidecar.data(), static_cast<std::streamsize>(sidecar.size()));
        if (result.ok) BinTools::Write(result.shape, output);
        output.flush();
        if (!output) return unavailable;
        if (std::chrono::steady_clock::now() >= parameters.deadline) return timed_out;
        return static_cast<int>(result.ok ? ExecExit::success : ExecExit::construction);
    } catch (...) {
        return unavailable;
    }
#else
    (void)argc;
    (void)argv;
    (void)build;
    return 103;
#endif
}

void write_shape_table(std::ostream& out, const std::vector<TopoDS_Shape>& shapes) {
    BinTools_ShapeSet set;
    set.SetWithTriangles(Standard_True);
    set.SetWithNormals(Standard_True);
    set.SetFormatNb(BinTools_FormatVersion_VERSION_4);
    for (const TopoDS_Shape& shape : shapes) set.Add(shape);
    set.Write(out);
    for (const TopoDS_Shape& shape : shapes) set.Write(shape, out);
}

std::vector<TopoDS_Shape> read_shape_table(std::istream& in, std::uint64_t count) {
    BinTools_ShapeSet set;
    set.SetWithTriangles(Standard_True);  // as BinTools::Read: honors the stream's flag
    set.Read(in);
    std::vector<TopoDS_Shape> shapes;
    shapes.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(count, 65536)));
    for (std::uint64_t i = 0; i < count; ++i) {
        TopoDS_Shape shape;
        set.ReadSubs(shape, in, set.NbShapes());
        if (shape.IsNull() || !in) throw std::runtime_error("truncated shape table");
        shapes.push_back(std::move(shape));
    }
    return shapes;
}

namespace {
std::atomic<long long> g_decode_limit_ms{0};

#if defined(CHUDWARE_SHAPE_WORKER)
constexpr const char* kDecodeCommand = "--decode-v1";

// Far beyond what reading takes on a slow computer: it only ends a read that would never end.
std::chrono::steady_clock::time_point decode_deadline(ShapeDecodeFormat format,
                                                      std::int64_t bytes) {
    long long ms = g_decode_limit_ms.load(std::memory_order_relaxed);
    if (ms <= 0) {
        const bool exchange = format == ShapeDecodeFormat::step || format == ShapeDecodeFormat::iges;
        ms = exchange ? 120'000 + 30'000 * (bytes >> 20) : 60'000 + 3'000 * (bytes >> 20);
    }
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
}

IsolatedShapes decode_isolated(ShapeDecodeFormat format, int request, bool allow_partial) {
    IsolatedShapes result;
    const std::filesystem::path worker = worker_executable();
    const int pinned = worker.empty() ? -1 : open_verified_worker(worker);
    if (pinned < 0) {
        result.notes = "{\"details\":{\"helper\":\"missing_or_changed\"}}";
        return result;
    }
    const auto deadline = decode_deadline(format, fd_size(request));
    const std::array<std::string, 6> args{
        kDecodeCommand, std::to_string(static_cast<unsigned>(format)),
        allow_partial ? "1" : "0", "0", std::to_string(deadline_ns(deadline)),
        std::to_string(own_pid())};
    WorkerReply reply = run_worker_job(worker, pinned, args, request, deadline,
                                       /*restricted=*/true, [&](std::istream& in) {
                                           std::uint64_t count = 0;
                                           in.read(reinterpret_cast<char*>(&count), sizeof(count));
                                           if (in) result.shapes = read_shape_table(in, count);
                                       });
    fd_close(pinned);
    result.failure = reply.failure;
    result.notes = std::move(reply.sidecar);
    if (result.failure != ShapeBuildFailure::none) result.shapes.clear();
    return result;
}

int open_request_file(const std::string& path) {
#if defined(_WIN32)
    OwnedHandle file(::CreateFileW(std::filesystem::u8path(path).c_str(), GENERIC_READ,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file.valid()) return -1;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(file.value), _O_BINARY | _O_RDONLY);
    if (fd >= 0) file.value = nullptr;  // the descriptor owns it now
    return fd;
#else
    const int opened = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (opened < 0 || opened >= 6) return opened;
    const int fd = ::fcntl(opened, F_DUPFD_CLOEXEC, 6);  // 3 to 5 belong to the worker
    ::close(opened);
    return fd;
#endif
}
#endif
}  // namespace

void set_shape_decode_limit(std::chrono::milliseconds limit) {
    g_decode_limit_ms.store(std::max<long long>(0, limit.count()), std::memory_order_relaxed);
}

IsolatedShapes decode_shapes_isolated(ShapeDecodeFormat format, std::string_view bytes) {
#if defined(CHUDWARE_SHAPE_WORKER)
    const int request = anonymous_temp_file();
    if (request < 0) return {};
    IsolatedShapes result;
    FdOutputBuffer buffer(request);
    std::ostream out(&buffer);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
    if (out && fd_seek(request, 0, SEEK_SET) == 0)
        result = decode_isolated(format, request, false);
    fd_close(request);
    return result;
#else
    (void)format;
    (void)bytes;
    return {};
#endif
}

IsolatedShapes decode_shape_file_isolated(ShapeDecodeFormat format, const std::string& path,
                                          bool allow_partial) {
#if defined(CHUDWARE_SHAPE_WORKER)
    const int request = open_request_file(path);
    if (request < 0)
        return {ShapeBuildFailure::construction, {}, "{\"message\":\"the file cannot be opened\"}"};
    IsolatedShapes result = decode_isolated(format, request, allow_partial);
    fd_close(request);
    return result;
#else
    (void)format;
    (void)path;
    (void)allow_partial;
    return {};
#endif
}

bool is_shape_decode_command(int argc, char** argv) {
#if defined(CHUDWARE_SHAPE_WORKER)
    return argc > 1 && std::strcmp(argv[1], kDecodeCommand) == 0;
#else
    (void)argc;
    (void)argv;
    return false;
#endif
}

#if defined(CHUDWARE_SHAPE_WORKER)
namespace {
// For the test of the sandbox: which of the things a decode never needs still work here.
std::string remaining_rights() {
    std::string can = "can:";
    const char* folder = std::getenv("CHUDWARE_TEST_DECODE_DIR");
    const std::filesystem::path probe =
        std::filesystem::path(folder ? folder : ".") / "written-by-decode-worker";
    if (std::ofstream(probe, std::ios::binary) << 'x') can += " write";
#if defined(_WIN32)
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    std::wstring command = L"cmd.exe /c exit";
    if (::CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                         nullptr, nullptr, &startup, &child)) {
        ::CloseHandle(child.hThread);
        ::CloseHandle(child.hProcess);
        can += " start";
    }
#else
    const pid_t child = ::fork();
    if (child == 0) ::_exit(0);
    if (child > 0) can += " start";
#endif
    return can;
}
}  // namespace
#endif

int shape_decode_worker_main(int argc, char** argv, const ShapeWorkerDecode& decode) {
#if defined(CHUDWARE_SHAPE_WORKER)
    constexpr int unavailable = static_cast<int>(ExecExit::unavailable);
#if defined(__linux__)
    ::close(kWorkerExecutable);  // needed only for the exec
#endif
    unsigned format = 0, partial = 0, reserved = 0;
    std::int64_t until = 0;
    long parent = 0;
    if (argc != 7 || !is_shape_decode_command(argc, argv) || !decode ||
        !parse_integer(argv[2], format) || !parse_integer(argv[3], partial) ||
        !parse_integer(argv[4], reserved) || !parse_integer(argv[5], until) ||
        !parse_integer(argv[6], parent) || format < 1 || format > 5 || partial > 1 ||
        reserved != 0 || parent <= 1)
        return unavailable;
    WorkerStreams streams;
    if (!enter_worker(parent, streams)) return unavailable;
    ShapeDecodeRequest request;
    request.format = static_cast<ShapeDecodeFormat>(format);
    request.allow_partial = partial != 0;
#if !defined(_WIN32)
    // On Windows the path stays empty and the reader takes standard input, which is the request:
    // this process may not be allowed to open the file by name.
    if (request.format == ShapeDecodeFormat::iges) request.path = descriptor_path(streams.request);
#endif
    if (!restrict_decode_worker()) return unavailable;
    bool rights_only = false;
    if (const char* fault = std::getenv("CHUDWARE_TEST_DECODE_FAULT")) {
        if (std::strcmp(fault, "crash") == 0) ::raise(SIGSEGV);
        if (std::strcmp(fault, "unavailable") == 0) return unavailable;
        if (std::strcmp(fault, "hang") == 0)
            for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
        rights_only = std::strcmp(fault, "rights") == 0;
    }
    g_bounded_task = true;
    std::vector<TopoDS_Shape> shapes;
    std::string notes;
    bool accepted = false;
    if (rights_only) notes = "{\"message\":\"" + remaining_rights() + "\"}";
    else try {
        FdInputBuffer input_buffer(streams.request);
        std::istream input(&input_buffer);
        input.imbue(std::locale::classic());
        request.input = &input;
        accepted = decode(request, shapes, notes);
    } catch (...) {
        accepted = false;  // out of memory, or a kernel exception: the data is not usable
    }
    try {
        FdOutputBuffer output_buffer(streams.answer);
        std::ostream output(&output_buffer);
        output.imbue(std::locale::classic());
        const std::uint64_t length = notes.size(), count = shapes.size();
        output.write(reinterpret_cast<const char*>(&length), sizeof(length));
        output.write(notes.data(), static_cast<std::streamsize>(notes.size()));
        if (accepted) {
            output.write(reinterpret_cast<const char*>(&count), sizeof(count));
            write_shape_table(output, shapes);
        }
        output.flush();
        if (!output) return unavailable;
    } catch (...) {
        return unavailable;
    }
    return static_cast<int>(accepted ? ExecExit::success : ExecExit::construction);
#else
    (void)argc;
    (void)argv;
    (void)decode;
    return 103;
#endif
}

IsolatedTaskResult isolate_task(const std::function<std::string()>& run,
                               std::chrono::steady_clock::time_point deadline) {
#if defined(__unix__) || defined(__APPLE__)
    using Status = IsolatedTaskStatus;
    if (std::chrono::steady_clock::now() >= deadline) return {Status::timed_out, {}};
    int output[2];
#if defined(__linux__)
    if (::pipe2(output, O_CLOEXEC) != 0) return {};
#else
    if (::pipe(output) != 0) return {};
#endif
    if (::fcntl(output[0], F_SETFL, O_NONBLOCK) < 0 ||
        ::fcntl(output[0], F_SETFD, FD_CLOEXEC) < 0 ||
        ::fcntl(output[1], F_SETFD, FD_CLOEXEC) < 0) {
        ::close(output[0]);
        ::close(output[1]);
        return {};
    }
    const pid_t parent = ::getpid();
    const pid_t pid = fork_alone();
    if (pid < 0) {
        ::close(output[0]);
        ::close(output[1]);
        return {};
    }
    if (pid == 0) {
        chudware::pool::mark_forked_child();
        // Never retain a daemon listener, worker control socket, or GUI stream.
        // fd 3 is the sole result channel; normal native diagnostics go to null.
        if (::setpgid(0, 0) != 0) ::_exit(1);
        ::close(output[0]);
        if (output[1] != 3 && ::dup2(output[1], 3) < 0) ::_exit(1);
        if (::fcntl(3, F_SETFD, FD_CLOEXEC) < 0) ::_exit(1);
        const int nullfd = ::open("/dev/null", O_RDWR);
        if (nullfd < 0) ::_exit(1);
        for (int fd = 0; fd < 3; ++fd)
            if (::dup2(nullfd, fd) < 0) ::_exit(1);
        chudware::platform::closeInheritedFds(4);
        chudware::platform::guardParentDeath(parent);
        for (const int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT, SIGTRAP, SIGPIPE})
            ::signal(sig, SIG_DFL);
        g_bounded_task = true;
        try {
            const std::string payload = run();
            std::size_t sent = 0;
            while (sent < payload.size()) {
                const ssize_t n = ::write(3, payload.data() + sent, payload.size() - sent);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) ::_exit(1);
                sent += static_cast<std::size_t>(n);
            }
            ::_exit(0);
        } catch (...) {
            ::_exit(1);
        }
    }
    ::setpgid(pid, pid);  // mirror the child; either side may win the race
    ::close(output[1]);
    int status = 0;
    bool reaped = false;
    auto finish = [&](Status result) -> IsolatedTaskResult {
        // Include unexpected descendants, not just the immediate rebuild process.
        ::kill(-pid, SIGKILL);
        if (!reaped) {
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        ::close(output[0]);
        return {result, {}};
    };
    std::string payload;
    bool eof = false;
    constexpr std::size_t max_payload = 16 * 1024 * 1024;
    for (;;) {
        if (std::chrono::steady_clock::now() >= deadline) return finish(Status::timed_out);
        char chunk[16384];
        const ssize_t n = ::read(output[0], chunk, sizeof(chunk));
        if (n > 0) {
            if (payload.size() + static_cast<std::size_t>(n) > max_payload)
                return finish(Status::failed);
            payload.append(chunk, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) eof = true;
        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return finish(Status::failed);
        if (!reaped) {
            const pid_t got = ::waitpid(pid, &status, WNOHANG);
            if (got == pid) reaped = true;
            else if (got < 0 && errno != EINTR) return finish(Status::failed);
        }
        if (reaped && eof) {
            if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return finish(Status::failed);
            finish(Status::completed);
            return {Status::completed, std::move(payload)};
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        struct pollfd pfd = {output[0], POLLIN, 0};
        if (::poll(&pfd, 1, static_cast<int>(std::clamp<long long>(remaining, 1, 10))) < 0 &&
            errno != EINTR)
            return finish(Status::failed);
    }
#else
    (void)run;
    (void)deadline;
    return {};
#endif
}

}  // namespace chudware::util
