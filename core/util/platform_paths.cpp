// See util/platform_paths.h.
#include "util/platform_paths.h"

#include <cstdlib>

#if defined(__EMSCRIPTEN__)
// Browser: no executable image, no process table. Both queries answer "unknown".
#elif defined(_WIN32)
// Guarded: the CEF helper target already defines this on the command line and
// compiles /W4 /WX, so a bare redefinition is a hard error there (C4005).
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <appmodel.h>
#  include <cstring>
#  include <cwctype>
#else
#  include <cerrno>
#  include <climits>
#  include <csignal>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <mach-o/dyld.h>
#    include <sys/sysctl.h>
#    include <vector>
#  else
#    include <charconv>
#    include <cstdint>
#    include <cstdio>
#    include <cstring>
#    include <fcntl.h>
#    include <fstream>
#    include <sys/file.h>
#    include <sys/stat.h>
#  endif
#endif

namespace chudware::platform {

#if defined(_WIN32)
namespace {
std::string utf8(const std::wstring& w) {
    const int len = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0,
                                          nullptr, nullptr);
    if (len <= 0) return std::string();
    std::string out((size_t)len, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), len, nullptr,
                          nullptr);
    return out;
}
}  // namespace
#endif

std::string environmentUtf8(const char* name) {
#if defined(_WIN32)
    const wchar_t* value = ::_wgetenv(std::wstring(name, name + std::strlen(name)).c_str());
    return value ? utf8(value) : std::string();
#else
    const char* value = std::getenv(name);
    return value ? value : "";
#endif
}

std::string executablePath() {
#if defined(__EMSCRIPTEN__)
    return std::string();
#elif defined(_WIN32)
    // GetModuleFileNameW truncates instead of failing when the buffer is short
    // (and pre-Win10 does not even set ERROR_INSUFFICIENT_BUFFER), so grow
    // until the returned length is strictly inside the buffer.
    std::wstring w(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, w.data(), (DWORD)w.size());
        if (n == 0) return std::string();
        if (n < w.size()) {
            w.resize(n);
            break;
        }
        if (w.size() >= 32768) return std::string();  // longest NT path
        w.resize(w.size() * 2);
    }
    return utf8(w);
#elif defined(__APPLE__)
    uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size);  // size query; the -1 return is expected
    if (size == 0) return std::string();
    std::vector<char> raw(size);
    if (::_NSGetExecutablePath(raw.data(), &size) != 0) return std::string();
    // The raw value is whatever exec was handed: possibly relative, possibly
    // through a symlink. Callers compare it against staged install layouts, so
    // canonicalise it the way /proc/self/exe already is on Linux.
    char resolved[PATH_MAX];
    if (::realpath(raw.data(), resolved)) return std::string(resolved);
    return std::string(raw.data());
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n <= 0) return std::string();
    buf[n] = '\0';
    return std::string(buf, (size_t)n);
#endif
}

bool processAlive(long pid) {
    if (pid <= 1) return false;
#if defined(__EMSCRIPTEN__)
    return false;
#elif defined(_WIN32)
    const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return false;
    DWORD code = 0;
    const bool alive = ::GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    ::CloseHandle(h);
    return alive;
#else
    // ESRCH = gone. EPERM = alive but someone else's.
    if (::kill((pid_t)pid, 0) != 0 && errno != EPERM) return false;
#  if defined(__linux__)
    char path[64];
    std::snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    std::FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char buf[512];
    const bool read = std::fgets(buf, sizeof buf, f) != nullptr;
    std::fclose(f);
    if (!read) return true;
    // "pid (comm) state ..." — comm may contain spaces and parens, so the state
    // is the first token after the LAST ')'.
    const char* rp = std::strrchr(buf, ')');
    if (!rp || !rp[1]) return true;
    return rp[2] != 'Z';
#  elif defined(__APPLE__)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)pid};
    struct kinfo_proc kp;
    size_t len = sizeof kp;
    if (::sysctl(mib, 4, &kp, &len, nullptr, 0) != 0 || len == 0) return false;
    return kp.kp_proc.p_stat != SZOMB;
#  else
    return true;  // no portable zombie query; kill(2) said it exists
#  endif
#endif
}

std::filesystem::path developerSourceRoot() {
#if defined(__EMSCRIPTEN__)
    return {};
#else
    std::error_code ec;
    for (auto root : {std::filesystem::u8path(executablePath()).parent_path(),
                      std::filesystem::current_path(ec)}) {
        while (!root.empty()) {
            if (std::filesystem::is_regular_file(root / "services" / "worker_main.py", ec))
                return root;
            const auto parent = root.parent_path();
            if (parent == root) break;
            root = parent;
        }
    }
    return {};
#endif
}

void usePrivateTempFolder() {
#if defined(__linux__)
    // The rule ipc_discovery.cpp applies: a real folder, the user's own, closed to others.
    const auto isPrivate = [](const std::string& path) {
        struct stat st{};
        return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) &&
               st.st_uid == ::getuid() && (st.st_mode & 077) == 0;
    };
    const char* current = std::getenv("TMPDIR");
    const std::string base = current && *current ? current : "/tmp";
    std::string folder = base;
    if (!isPrivate(base)) {
        folder = base + "/chudware-" + std::to_string(::getuid());
        ::mkdir(folder.c_str(), 0700);
        if (!isPrivate(folder)) {  // someone else made it first
            folder = base + "/chudware-XXXXXX";
            if (!::mkdtemp(folder.data())) return;
        }
        ::setenv("TMPDIR", folder.c_str(), 1);
    }
    // systemd-tmpfiles deletes what is old in /tmp, but leaves a locked folder alone. Open until
    // the process ends.
    const int hold = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (hold >= 0) ::flock(hold, LOCK_SH | LOCK_NB);
#endif
}

std::string mappedModulePath(const void* symbol) {
#if defined(__linux__)
    const auto address = reinterpret_cast<std::uintptr_t>(symbol);
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        const std::size_t dash = line.find('-');
        const std::size_t end = line.find(' ', dash);
        if (dash == std::string::npos || end == std::string::npos) continue;
        std::uintptr_t first = 0, last = 0;
        const auto a = std::from_chars(line.data(), line.data() + dash, first, 16);
        const auto b = std::from_chars(line.data() + dash + 1, line.data() + end, last, 16);
        if (a.ec != std::errc{} || a.ptr != line.data() + dash ||
            b.ec != std::errc{} || b.ptr != line.data() + end ||
            address < first || address >= last) continue;
        std::size_t position = end;
        // Skip permissions, file offset, device and inode, preserving spaces
        // in the pathname itself.
        for (int field = 0; field < 4; ++field) {
            position = line.find_first_not_of(" \t", position);
            if (position == std::string::npos) return {};
            position = line.find_first_of(" \t", position);
            if (position == std::string::npos) return {};
        }
        position = line.find_first_not_of(" \t", position);
        if (position != std::string::npos && line[position] == '/')
            return line.substr(position);
        return {};
    }
    return {};
#else
    (void)symbol;
    return {};
#endif
}

bool packagedApp() {
#if defined(_WIN32)
    UINT32 length = 0;
    return ::GetCurrentPackageFullName(&length, nullptr) != APPMODEL_ERROR_NO_PACKAGE;
#else
    return false;
#endif
}

#if defined(_WIN32)
namespace {
// Rename `from` to `to` in the same folder where a plain rename is refused. POSIX semantics
// replace a file that others hold open, as long as they share delete. A bare name keeps
// Windows from opening the folder for writing, which fails while anyone holds the folder
// without sharing write; only the NT call reads a bare name as "in the same folder".
bool renameWithinFolder(const std::filesystem::path& from, const std::filesystem::path& to) {
    if (from.parent_path() != to.parent_path()) return false;
    struct IoStatus {
        void* status;
        ULONG_PTR information;
    };
    using SetInformationFile = LONG(NTAPI*)(HANDLE, IoStatus*, void*, ULONG, int);
    static const auto setInformationFile = reinterpret_cast<SetInformationFile>(
        reinterpret_cast<void*>(
            ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile")));
    if (!setInformationFile) return false;
    struct RenameInfo {  // FILE_RENAME_INFORMATION_EX
        DWORD flags;
        HANDLE root;
        DWORD nameBytes;
        wchar_t name[MAX_PATH];
    } info{};
    const std::wstring name = to.filename().native();
    if (name.empty() || name.size() >= MAX_PATH) return false;
    info.flags = 0x3;  // FILE_RENAME_REPLACE_IF_EXISTS | FILE_RENAME_POSIX_SEMANTICS
    info.nameBytes = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    std::memcpy(info.name, name.data(), info.nameBytes);
    const HANDLE file = ::CreateFileW(from.c_str(), DELETE | SYNCHRONIZE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    IoStatus io{};
    constexpr int kFileRenameInformationEx = 65;
    const LONG status =
        setInformationFile(file, &io, &info, sizeof(info), kFileRenameInformationEx);
    ::CloseHandle(file);
    return status >= 0;
}
}  // namespace
#endif

bool replaceFile(const std::filesystem::path& from, const std::filesystem::path& to,
                 std::error_code& ec) {
    std::filesystem::rename(from, to, ec);
#if defined(_WIN32)
    for (int i = 0; i < 300 && (ec.value() == ERROR_ACCESS_DENIED ||
                                ec.value() == ERROR_SHARING_VIOLATION); ++i) {
        if (renameWithinFolder(from, to)) {
            ec.clear();
            break;
        }
        ::Sleep(10);
        std::filesystem::rename(from, to, ec);
    }
#endif
    return !ec;
}

std::filesystem::path onDiskSpelling(const std::filesystem::path& p) {
#if defined(_WIN32)
    if (!p.is_absolute()) return p;
    std::wstring root = p.root_name().native();
    if (root.size() == 2 && root[1] == L':') root[0] = static_cast<wchar_t>(::towupper(root[0]));
    std::filesystem::path out = std::filesystem::path(root) / p.root_directory();
    bool on_disk = true;
    for (const auto& part : p.relative_path()) {
        const std::wstring& name = part.native();
        // FindFirstFile reads '*' and '?' as wildcards; no Windows file has them anyway.
        if (!on_disk || name.empty() || name == L"." || name == L".." ||
            name.find_first_of(L"*?") != std::wstring::npos) {
            out /= part;
            continue;
        }
        const std::filesystem::path next = out / part;
        WIN32_FIND_DATAW data;
        const HANDLE found = ::FindFirstFileExW(next.c_str(), FindExInfoBasic, &data,
                                                FindExSearchNameMatch, nullptr, 0);
        if (found == INVALID_HANDLE_VALUE) {
            on_disk = false;
            out = next;
            continue;
        }
        ::FindClose(found);
        out /= data.cFileName;
    }
    return out;
#else
    return p;
#endif
}

}  // namespace chudware::platform
