// Owner-private daemon state primitives. Never rely on the process umask.
#pragma once
#include <atomic>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <fcntl.h>
#include <io.h>
#include <vector>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace chudware_ipc {
#ifdef _WIN32
// Protected DACL: this account and SYSTEM only, including inherited children.
class PrivateSecurity {
public:
    PrivateSecurity() {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return;
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        user_.resize(size);
        const bool ok = size && GetTokenInformation(token, TokenUser, user_.data(), size, &size);
        CloseHandle(token);
        if (!ok) return;
        mayAdopt_ = !defaultOwner(userSid());
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(userSid(), &sid)) return;
        // Elevated tokens can default to Administrators as object owner. Keep
        // ownership bound to TokenUser, matching protect() and ordinary launches.
        const std::wstring sddl = L"O:" + std::wstring(sid) +
            L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;" + sid + L")";
        LocalFree(sid);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                sddl.c_str(), SDDL_REVISION_1, &descriptor_, nullptr)) return;
        attributes.nLength = sizeof attributes;
        attributes.lpSecurityDescriptor = descriptor_;
    }
    ~PrivateSecurity() { if (descriptor_) LocalFree(descriptor_); }
    bool valid() const { return descriptor_ != nullptr; }
    // ReOpenFile can fail for directories even when the account has WRITE_OWNER.
    // Request it on the original handle when the token can create group-owned
    // objects. A user-owned object may permit DACL changes but not owner changes.
    HANDLE openForProtection(const std::filesystem::path& path, DWORD access, DWORD sharing,
                             LPSECURITY_ATTRIBUTES creation, DWORD disposition, DWORD flags) const {
        const auto open = [&](DWORD extra) {
            return CreateFileW(path.c_str(), access | READ_CONTROL | WRITE_DAC | extra,
                               sharing, creation, disposition, flags, nullptr);
        };
        if (mayAdopt_) {
            HANDLE h = open(WRITE_OWNER);
            if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_ACCESS_DENIED) return h;
        }
        return open(0);
    }
    bool protect(HANDLE handle) const {
        PSID owner = nullptr;
        PACL current = nullptr;
        PSECURITY_DESCRIPTOR existing = nullptr;
        if (!valid() || GetSecurityInfo(handle, SE_FILE_OBJECT,
                                       OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                       &owner, nullptr, &current, nullptr, &existing) != ERROR_SUCCESS)
            return false;
        PACL acl = nullptr;
        BOOL present = FALSE, defaulted = FALSE;
        if (!GetSecurityDescriptorDacl(descriptor_, &present, &acl, &defaulted) || !present) {
            LocalFree(existing);
            return false;
        }
        const bool ours = owner && EqualSid(owner, userSid());
        // An administrator's other programs, the GUI included, create files owned by the
        // Administrators group. Take those over; any other owner is refused.
        const bool adopt = !ours && owner && defaultOwner(owner);
        // Writing a directory's DACL makes Windows re-apply inheritance to everything under
        // it. %APPDATA%\Chudware holds the helper tools (about 70,000 files), so rewriting an
        // unchanged DACL on every lock claim held a later start for 30 seconds. Write only
        // what differs.
        SECURITY_DESCRIPTOR_CONTROL control = 0;
        DWORD revision = 0;
        const bool already = ours && GetSecurityDescriptorControl(existing, &control, &revision) &&
                             (control & SE_DACL_PROTECTED) && sameAces(current, acl);
        LocalFree(existing);
        if (already) return true;
        if (!ours && !adopt) return false;
        return SetSecurityInfo(handle, SE_FILE_OBJECT,
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION |
                (adopt ? OWNER_SECURITY_INFORMATION : 0),
            adopt ? userSid() : nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS;
    }
    SECURITY_ATTRIBUTES attributes{};
private:
    static bool sameAces(PACL a, PACL b) {
        if (!a || !b || a->AceCount != b->AceCount) return false;
        for (WORD i = 0; i < a->AceCount; ++i) {
            void* x = nullptr;
            void* y = nullptr;
            if (!GetAce(a, i, &x) || !GetAce(b, i, &y)) return false;
            const WORD size = static_cast<ACE_HEADER*>(x)->AceSize;
            if (size != static_cast<ACE_HEADER*>(y)->AceSize || std::memcmp(x, y, size) != 0)
                return false;
        }
        return true;
    }
    // The owner Windows gives to what this process creates: Administrators when elevated.
    static bool defaultOwner(PSID owner) {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        alignas(TOKEN_OWNER) unsigned char buffer[sizeof(TOKEN_OWNER) + SECURITY_MAX_SID_SIZE];
        DWORD size = 0;
        const bool same = GetTokenInformation(token, TokenOwner, buffer, sizeof buffer, &size) &&
            EqualSid(owner, reinterpret_cast<TOKEN_OWNER*>(buffer)->Owner);
        CloseHandle(token);
        return same;
    }
    PSID userSid() const {
        return user_.empty() ? nullptr : reinterpret_cast<const TOKEN_USER*>(user_.data())->User.Sid;
    }
    std::vector<unsigned char> user_;
    PSECURITY_DESCRIPTOR descriptor_ = nullptr;
    bool mayAdopt_ = false;
};

inline PrivateSecurity& privateSecurity() {
    static PrivateSecurity security;
    return security;
}
#endif

// Creates missing ancestors privately; tightens only the requested leaf, never
// the user's existing home/XDG ancestors. Rejects symlinks/reparse points.
inline bool privateDir(const std::string& path) {
    if (path.empty()) return false;
    const auto target = std::filesystem::u8path(path).lexically_normal();
#ifdef _WIN32
    auto& security = privateSecurity();
    if (!security.valid()) return false;
    std::filesystem::path current;
    for (const auto& part : target) {
        current /= part;
        if (current == current.root_name() || current == current.root_path()) continue;
        if (!CreateDirectoryW(current.c_str(), &security.attributes) &&
            GetLastError() != ERROR_ALREADY_EXISTS) return false;
        const DWORD attrs = GetFileAttributesW(current.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
            (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    }
    HANDLE dir = security.openForProtection(target, 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    if (dir == INVALID_HANDLE_VALUE) return false;
    FILE_ATTRIBUTE_TAG_INFO info{};
    const bool ok = GetFileInformationByHandleEx(dir, FileAttributeTagInfo, &info, sizeof info) &&
        !(info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && security.protect(dir);
    CloseHandle(dir);
    return ok;
#else
    int fd = ::open(target.is_absolute() ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    for (const auto& part : target.relative_path()) {
        const std::string name = part.string();
        if (name == ".") continue;
        if (name == ".." || (::mkdirat(fd, name.c_str(), 0700) != 0 && errno != EEXIST)) {
            ::close(fd);
            return false;
        }
        const int next = ::openat(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        ::close(fd);
        if (next < 0) return false;
        fd = next;
    }
    struct stat st{};
    const bool ok = ::fstat(fd, &st) == 0 && st.st_uid == ::geteuid() &&
                    ::fchmod(fd, 0700) == 0;
    ::close(fd);
    return ok;
#endif
}

// Opens without following a leaf link, validates ownership/type BEFORE truncate,
// and establishes private permissions before any confidential bytes are written.
inline FILE* privateFile(const std::string& path, bool append = false, bool exclusive = false) {
#ifdef _WIN32
    auto& security = privateSecurity();
    if (!security.valid()) return nullptr;
    HANDLE handle = security.openForProtection(std::filesystem::u8path(path),
        GENERIC_WRITE, FILE_SHARE_READ, &security.attributes,
        exclusive ? CREATE_NEW : OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT);
    if (handle == INVALID_HANDLE_VALUE) return nullptr;
    FILE_ATTRIBUTE_TAG_INFO info{};
    BY_HANDLE_FILE_INFORMATION fileInfo{};
    if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &info, sizeof info) ||
        (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        !GetFileInformationByHandle(handle, &fileInfo) || fileInfo.nNumberOfLinks != 1 ||
        !security.protect(handle)) {
        CloseHandle(handle);
        return nullptr;
    }
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(handle, zero, nullptr, append ? FILE_END : FILE_BEGIN) ||
        (!append && !SetEndOfFile(handle))) {
        CloseHandle(handle);
        return nullptr;
    }
    const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_BINARY | _O_WRONLY);
    if (fd < 0) { CloseHandle(handle); return nullptr; }
    FILE* stream = _fdopen(fd, append ? "ab" : "wb");
    if (!stream) _close(fd);
#else
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC |
                         (append ? O_APPEND : 0) | (exclusive ? O_EXCL : 0), 0600);
    if (fd < 0) return nullptr;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() ||
        st.st_nlink != 1 || ::fchmod(fd, 0600) != 0 || (!append && ::ftruncate(fd, 0) != 0)) {
        ::close(fd);
        return nullptr;
    }
    FILE* stream = ::fdopen(fd, append ? "ab" : "wb");
    if (!stream) ::close(fd);
#endif
    return stream;
}

inline bool privateWrite(const std::string& path, const std::string& text) {
    FILE* stream = privateFile(path);
    if (!stream) return false;
    const bool written = std::fwrite(text.data(), 1, text.size(), stream) == text.size();
    return std::fclose(stream) == 0 && written;
}

// The file must already have been flushed by stdio. Publish only complete,
// durable data, without replacing an existing recovery artifact.
inline bool syncPrivateFile(FILE* stream) {
    if (std::fflush(stream) != 0) return false;
#ifdef _WIN32
    const intptr_t handle = _get_osfhandle(_fileno(stream));
    return handle != -1 && FlushFileBuffers(reinterpret_cast<HANDLE>(handle));
#else
    return ::fsync(::fileno(stream)) == 0;
#endif
}

inline bool syncParentDirectory(const std::string& path) {
#ifdef _WIN32
    // MOVEFILE_WRITE_THROUGH below flushes the rename on Windows.
    (void)path;
    return true;
#else
    const auto parent = std::filesystem::u8path(path).parent_path();
    const int fd = ::open((parent.empty() ? "." : parent.string()).c_str(),
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
#endif
}

inline std::string privateStageName(const std::string& destination) {
    static std::atomic<unsigned long long> serial{0};
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = ::getpid();
#endif
    return destination + ".tmp-" + std::to_string(pid) + "-" +
           std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
}

inline bool publishPrivateFile(const std::string& stage, const std::string& destination) {
#ifdef _WIN32
    if (!MoveFileExW(std::filesystem::u8path(stage).c_str(),
                     std::filesystem::u8path(destination).c_str(), MOVEFILE_WRITE_THROUGH))
        return false;
#else
    // link is an atomic no-replace publish on the same filesystem.
    if (::link(stage.c_str(), destination.c_str()) != 0) return false;
    if (::unlink(stage.c_str()) != 0) return false;
#endif
    return syncParentDirectory(destination);
}

inline bool privateCopy(const std::string& source, const std::string& destination) {
#ifdef _WIN32
    FILE* input = _wfopen(std::filesystem::u8path(source).c_str(), L"rb");
#else
    FILE* input = std::fopen(source.c_str(), "rb");
#endif
    if (!input) return false;
    const std::string stage = privateStageName(destination);
    FILE* output = privateFile(stage, false, true);
    if (!output) { std::fclose(input); return false; }
    char buffer[16384];
    size_t size;
    bool ok = true;
    while ((size = std::fread(buffer, 1, sizeof buffer, input)) != 0)
        if (std::fwrite(buffer, 1, size, output) != size) { ok = false; break; }
    ok = ok && !std::ferror(input);
    std::fclose(input);
    if (ok) ok = syncPrivateFile(output);
    ok = std::fclose(output) == 0 && ok;
    if (ok) ok = publishPrivateFile(stage, destination);
    if (!ok) { std::error_code ec; std::filesystem::remove(stage, ec); }
    return ok;
}
}  // namespace chudware_ipc
