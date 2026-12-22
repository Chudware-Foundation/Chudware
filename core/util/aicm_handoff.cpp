// Implementation of AICM shared-memory handoff. See aicm_handoff.h.
#include "util/aicm_handoff.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef __EMSCRIPTEN__
// Browser never maps POSIX shm — loadAicmFile fetches via /files/aicm.
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace chudware {
namespace aicm_handoff {
namespace {

constexpr const char* kUriPrefix = "aicm-shm://";

std::mutex g_mu;
std::string g_publication_root;

struct PublicationRoot {
    bool enabled = false;
    std::string path;
};

PublicationRoot publication_root() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_publication_root.empty()) return {true, g_publication_root};
    const char* state = std::getenv("CHUDWARE_CELL_STATE");
    if (!state) return {};
    return {true, *state ? std::string(state) + "/mesh" : std::string()};
}

// Reserve before creating an OS object so simultaneous publishers see
// in-flight allocations too. Document meshes and studies have separate caps.
struct MappingPool {
    unsigned max_count;
    uint64_t bytes = 0;
    unsigned count = 0;
};
std::mutex g_mapping_mu;
MappingPool g_studies{32}, g_meshes{256};

struct MappingCharge {
    MappingPool& pool;
    size_t size;
    static std::unique_ptr<MappingCharge> reserve(MappingPool& pool, size_t size, uint64_t limit) {
        std::lock_guard<std::mutex> lk(g_mapping_mu);
        if (pool.count >= pool.max_count || size > limit || pool.bytes > limit - size) return {};
        std::unique_ptr<MappingCharge> charge(new MappingCharge{pool, size});
        pool.bytes += size;
        ++pool.count;
        return charge;
    }
    ~MappingCharge() {
        std::lock_guard<std::mutex> lk(g_mapping_mu);
        pool.bytes -= size;
        --pool.count;
    }
};

// Each logical revision has its own producer. Equal packets may share the
// backing object, which is removed only when the final reference goes away.
struct Publication {
    std::string uri;
    std::string private_root;
    std::unique_ptr<MappingCharge> mapping;
#ifdef _WIN32
    HANDLE handle = nullptr;
#endif
    size_t size = 0;
    ~Publication();
};

// An assembly can borrow unchanged chunks from the previous publication.
// The ranges are pinned by the caller for this synchronous write only.
struct Packet {
    const ByteRange* parts;
    size_t count;
    size_t size;

    const ByteRange* begin() const { return parts; }
    const ByteRange* end() const { return parts + count; }

    void copy_to(uint8_t* out) const {
        for (const auto& part : *this) {
            if (part.size) std::memcpy(out, part.data, part.size);
            out += part.size;
        }
    }

    bool equals(const uint8_t* other) const {
        for (const auto& part : *this) {
            if (part.size && std::memcmp(other, part.data, part.size)) return false;
            other += part.size;
        }
        return true;
    }

    size_t hint() const {
        // Mix the same windows regardless of where a packet was split.
        // This is only a lookup hint. Sharing always requires a full match.
        size_t hash = size;
        auto sample = [&](size_t offset, size_t length) {
            for (const auto& part : *this) {
                if (offset >= part.size) {
                    offset -= part.size;
                    continue;
                }
                const auto n = std::min(length, part.size - offset);
                for (size_t i = 0; i < n; ++i)
                    hash = (hash ^ part.data[offset + i]) * 16777619u;
                length -= n;
                if (!length) break;
                offset = 0;
            }
        };
        sample(0, std::min<size_t>(size, 2048));
        if (size > 2048) sample(size - 2048, 2048);
        // Moving one component often leaves both ends of a large assembly
        // unchanged. Check interior bytes before scanning a file candidate.
        if (size >= 1024 * 1024) {
            const auto stride = size / 64;
            for (size_t i = 0; i < 64; ++i)
                sample(i * stride + stride / 2, 128);
        }
        return hash;
    }
};

struct CacheEntry {
    std::weak_ptr<const std::vector<uint8_t>> producer;
    std::shared_ptr<Publication> backing;
};
std::unordered_map<std::string, CacheEntry> g_cache;

struct MapImpl {
    enum Kind { Shm, Heap };
    Kind kind = Heap;
#ifdef _WIN32
    HANDLE map = nullptr;
    void* view = nullptr;
    // Retire an engine-owned fallback only after closing its last view.
    std::shared_ptr<Publication> file_owner;
#else
    void* view = nullptr;
    size_t map_size = 0;
#endif
    std::unique_ptr<uint8_t[]> heap;
    std::shared_ptr<const std::vector<uint8_t>> retained;
};

std::string sanitize(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
        if (out.size() >= 180) break;
    }
    if (out.empty()) out = "x";
    return out;
}

std::string uri_for_name(const std::string& name) { return std::string(kUriPrefix) + name; }

std::string name_from_uri(const std::string& uri) {
    if (uri.rfind(kUriPrefix, 0) != 0) return {};
    return uri.substr(std::strlen(kUriPrefix));
}

unsigned long process_id() {
#ifdef _WIN32
    return static_cast<unsigned long>(::GetCurrentProcessId());
#elif defined(__EMSCRIPTEN__)
    return 0;
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

// A host, private service and render worker can all be publishing the
// same revision concurrently. Use a process scope for every physical name.
std::string object_key(const std::string& key) {
    return "p" + std::to_string(process_id()) + "_" + sanitize(key);
}

bool normalize_private_root(const std::string& root, std::string& normalized,
                            std::string& err) {
    if (root.empty() || root.find('\0') != std::string::npos) {
        err = "invalid AICM publication root";
        return false;
    }
    const auto path = std::filesystem::u8path(root);
    if (!path.is_absolute() || path == path.root_path()) {
        err = "AICM publication root must be an absolute directory";
        return false;
    }
    for (const auto& part : path) {
        if (part == "..") {
            err = "AICM publication root cannot contain traversal";
            return false;
        }
    }
    normalized = path.lexically_normal().string();
    while (normalized.size() > 1 && normalized.back() == '/') normalized.pop_back();
    if (normalized == "/") {
        err = "AICM publication root cannot be the filesystem root";
        return false;
    }
    return true;
}

bool private_filename(const std::string& name) {
    if (name.size() != 37 || name.compare(32, 5, ".aicm") != 0) return false;
    for (size_t i = 0; i < 32; ++i) {
        if (!((name[i] >= '0' && name[i] <= '9') ||
              (name[i] >= 'a' && name[i] <= 'f'))) return false;
    }
    return true;
}

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
// Walk from / with no-follow directory descriptors: neither publication nor cleanup
// can be redirected through a symlink in the configured state path.
int open_private_root(const std::string& root, bool create, std::string& err) {
    int fd = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        err = "cannot open AICM filesystem root";
        return -1;
    }
    size_t start = 1;
    while (start < root.size()) {
        size_t end = root.find('/', start);
        if (end == std::string::npos) end = root.size();
        const std::string part = root.substr(start, end - start);
        bool created = false;
        int next = ::openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && create && end == root.size()) {
            if (::mkdirat(fd, part.c_str(), 0700) == 0) created = true;
            else if (errno != EEXIST) {
                ::close(fd);
                err = "cannot create private AICM directory";
                return -1;
            }
            next = ::openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        }
        ::close(fd);
        if (next < 0) {
            err = "cannot open symlink-free AICM directory";
            return -1;
        }
        fd = next;
        if (created && ::fchmod(fd, 0700) != 0) {
            ::close(fd);
            err = "cannot protect private AICM directory";
            return -1;
        }
        start = end + 1;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_uid != ::geteuid() || (st.st_mode & 07777) != 0700) {
        ::close(fd);
        err = "AICM publication directory must be owned by this user and mode 0700";
        return -1;
    }
    return fd;
}

std::string publish_private_file(const std::string& root, const Packet& packet) {
    std::string err;
    const int dir = open_private_root(root, true, err);
    if (dir < 0) return {};
    std::string name;
    int fd = -1;
    for (int attempt = 0; attempt < 16; ++attempt) {
        uint8_t random[16];
        if (::getentropy(random, sizeof(random)) != 0) break;
        static constexpr char hex[] = "0123456789abcdef";
        name.resize(32);
        for (size_t i = 0; i < sizeof(random); ++i) {
            name[2 * i] = hex[random[i] >> 4];
            name[2 * i + 1] = hex[random[i] & 15];
        }
        name += ".aicm";
        fd = ::openat(dir, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) {
        ::close(dir);
        return {};
    }
    bool ok = ::fchmod(fd, 0600) == 0;
    for (const auto& part : packet) {
        size_t written = 0;
        while (ok && written < part.size) {
            const size_t chunk = std::min(part.size - written,
                                         static_cast<size_t>(std::numeric_limits<ssize_t>::max()));
            const ssize_t count = ::write(fd, part.data + written, chunk);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            written += static_cast<size_t>(count);
        }
        if (!ok) break;
    }
    if (::close(fd) != 0) ok = false;
    if (!ok) ::unlinkat(dir, name.c_str(), 0);
    ::close(dir);
    // No URI is exposed until the complete exclusive file has been closed.
    return ok ? root + "/" + name : std::string();
}

void unlink_private_file(const std::string& root, const std::string& uri) {
    const std::string prefix = root + "/";
    if (uri.rfind(prefix, 0) != 0 || !private_filename(uri.substr(prefix.size()))) return;
    std::string err;
    const int dir = open_private_root(root, false, err);
    if (dir < 0) return;
    ::unlinkat(dir, uri.c_str() + prefix.size(), 0);
    ::close(dir);
}

int open_private_file(const std::string& root, const std::string& uri,
                      size_t& size, std::string& err) {
    const std::string prefix = root + "/";
    if (uri.rfind(prefix, 0) != 0 || !private_filename(uri.substr(prefix.size()))) {
        err = "AICM uri is outside the private publication directory";
        return -1;
    }
    const int dir = open_private_root(root, false, err);
    if (dir < 0) return -1;
    const int fd = ::openat(dir, uri.c_str() + prefix.size(),
                            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    ::close(dir);
    struct stat st {};
    if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_uid != ::geteuid() || (st.st_mode & 07777) != 0600 || st.st_size < 0 ||
        static_cast<uintmax_t>(st.st_size) > std::numeric_limits<size_t>::max()) {
        if (fd >= 0) ::close(fd);
        err = "cannot open private AICM file";
        return -1;
    }
    size = static_cast<size_t>(st.st_size);
    return fd;
}

#if defined(__linux__)
// An unchanged producer can still have a missing or externally replaced file.
// Read in bounded blocks so a truncated file is a cache miss, even mid-read.
bool private_file_matches(const std::string& root, const std::string& uri,
                          const Packet& packet) {
    std::string err;
    size_t size = 0;
    const int fd = open_private_file(root, uri, size, err);
    if (fd < 0) return false;
    bool ok = size == packet.size;
    uint8_t block[16384];
    for (const auto& part : packet) {
        size_t offset = 0;
        while (ok && offset < part.size) {
            const auto count = ::read(fd, block, std::min(sizeof(block), part.size - offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0 || std::memcmp(block, part.data + offset, static_cast<size_t>(count))) {
                ok = false;
                break;
            }
            offset += static_cast<size_t>(count);
        }
        if (!ok) break;
    }
    ::close(fd);
    return ok;
}
#endif

bool map_private_file(const std::string& root, const std::string& uri,
                      Mapping& out, std::string& err, const Publication* owner) {
    auto impl = std::make_unique<MapImpl>();
    size_t size = 0;
    const int fd = open_private_file(root, uri, size, err);
    if (fd < 0) return false;
    if (owner && size != owner->size) {
        ::close(fd);
        err = "published AICM file size changed";
        return false;
    }
    void* view = size ? ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0) : nullptr;
    ::close(fd);
    if (view == MAP_FAILED) {
        err = "cannot map private AICM file";
        return false;
    }
    impl->kind = MapImpl::Shm; // The POSIX unmap path releases any mmap-backed bytes.
    impl->view = view;
    impl->map_size = size;
    out.impl = impl.release();
    out.data = static_cast<const uint8_t*>(view);
    out.size = size;
    return true;
}
#else
std::string publish_private_file(const std::string&, const Packet&) { return {}; }
void unlink_private_file(const std::string&, const std::string&) {}
bool map_private_file(const std::string&, const std::string&, Mapping&, std::string& err,
                      const Publication*) {
    err = "private AICM publication requires POSIX";
    return false;
}
#endif

#if defined(__linux__)
std::string desktop_file_root() {
    std::error_code ec;
    auto dir = std::filesystem::temp_directory_path(ec);
    if (ec || !dir.is_absolute()) return {};
    return (dir / ("chudware_mesh_" + std::to_string(::geteuid()))).string();
}
#endif

std::string publish_file(const std::string& key, const Packet& packet,
                         std::string& private_root) {
#if defined(__linux__)
    // Desktop fallbacks also carry private designs. Use exclusive, owner-only
    // files in a per-user directory even on hosts with a shared /tmp.
    (void)key;
    private_root = desktop_file_root();
    if (private_root.empty()) return {};
    return publish_private_file(private_root, packet);
#else
    (void)private_root;
    std::error_code ec;
    auto dir = std::filesystem::temp_directory_path(ec);
    if (ec || !dir.is_absolute()) return {};
    dir /= "chudware_cpp_docs";
    std::filesystem::create_directories(dir, ec);
    if (ec) return {};
    std::filesystem::path target = dir / (object_key(key) + ".aicm");
    std::ofstream f(target, std::ios::binary | std::ios::trunc);
    if (!f) return {};
    for (const auto& part : packet) {
        if (part.size) f.write(reinterpret_cast<const char*>(part.data),
                               static_cast<std::streamsize>(part.size));
        if (!f) break;
    }
    f.close();
    if (!f) {
        std::filesystem::remove(target, ec);
        return {};
    }
    const auto utf8 = target.u8string();
    return std::string(utf8.begin(), utf8.end());
#endif
}

#ifdef _WIN32
std::string shm_object_name(const std::string& key) { return "Local\\chudware_" + object_key(key); }

std::string publish_shm(const std::string& key, const Packet& packet, Publication& owner) {
    const auto n = packet.size;
    const std::string name = shm_object_name(key);
    const size_t total = 8 + n;
    HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                  static_cast<DWORD>((total >> 32) & 0xffffffffu),
                                  static_cast<DWORD>(total & 0xffffffffu), name.c_str());
    if (!h) return {};
    // An existing object is someone else's: a reader still holding the previous revision, or
    // a dead process whose id was reused. CreateFileMapping hands back that object at its old
    // size; writing it would corrupt a live mesh, so fall back to a private file instead.
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return {};
    }
    void* view = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, total);
    if (!view) {
        CloseHandle(h);
        return {};
    }
    auto* p = static_cast<uint8_t*>(view);
    const uint64_t sz = static_cast<uint64_t>(n);
    std::memcpy(p, &sz, 8);
    packet.copy_to(p + 8);
    UnmapViewOfFile(view);
    owner.handle = h;
    return uri_for_name(name);
}

bool map_shm(const std::string& name, Mapping& out, std::string& err) {
    auto impl = std::make_unique<MapImpl>();
    HANDLE h = OpenFileMappingA(FILE_MAP_READ, FALSE, name.c_str());
    if (!h) {
        err = "OpenFileMapping failed for " + name;
        return false;
    }
    void* view = MapViewOfFile(h, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(h);
        err = "MapViewOfFile failed for " + name;
        return false;
    }
    // The size field is whatever the publisher wrote; never trust it past the view.
    uint64_t sz = 0;
    MEMORY_BASIC_INFORMATION region{};
    const bool readable = VirtualQuery(view, &region, sizeof(region)) &&
                          region.RegionSize >= sizeof(sz);
    if (readable) std::memcpy(&sz, view, sizeof(sz));
    if (!readable || sz > region.RegionSize - sizeof(sz)) {
        UnmapViewOfFile(view);
        CloseHandle(h);
        err = "shm payload size exceeds mapping";
        return false;
    }
    impl->kind = MapImpl::Shm;
    impl->map = h;
    impl->view = view;
    out.impl = impl.release();
    out.data = static_cast<const uint8_t*>(view) + 8;
    out.size = static_cast<size_t>(sz);
    return true;
}
#elif defined(__EMSCRIPTEN__)
// Browser client: no POSIX shm. publish falls back to publish_file (MEMFS);
// consumers fetch aicm-shm:// via GET /files/aicm?shm=… (see loadAicmFile).
std::string shm_object_name(const std::string& key) { return "/chudware_" + object_key(key); }

std::string publish_shm(const std::string&, const Packet&, Publication&) {
    return {};
}

bool map_shm(const std::string& name, Mapping& /*out*/, std::string& err) {
    err = "aicm-shm unavailable under emscripten (" + name + "); use HTTP /files/aicm";
    return false;
}

#else  // POSIX
#if defined(__APPLE__)
// macOS rejects POSIX shm names longer than PSHMNAMLEN (31) with ENAMETOOLONG, and the
// pid-scoped "/chudware_p<pid>_<doc>_r<rev>" name exceeds it, which silently demoted every
// publish to the temp-file fallback. Use a short product prefix, and past the limit a
// pid-scoped FNV-1a digest of the key (at most 4 + 10 + 1 + 16 = 31 characters).
constexpr size_t kMacShmNameMax = 31;

std::string shm_object_name(const std::string& key) {
    std::string name = "/cw" + object_key(key);
    if (name.size() <= kMacShmNameMax) return name;
    uint64_t hash = 14695981039346656037ull;
    for (unsigned char c : sanitize(key)) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string digest(16, '0');
    for (int i = 15; i >= 0; --i, hash >>= 4) digest[static_cast<size_t>(i)] = kHex[hash & 0xf];
    return "/cwp" + std::to_string(process_id()) + "_" + digest;
}
#else
std::string shm_object_name(const std::string& key) { return "/chudware_" + object_key(key); }
#endif

#if defined(__linux__)
// A killed or crashed publisher runs no cleanup, so its objects would fill shared memory until
// the next restart of the computer. Each publisher therefore holds a lock on one empty object,
// chudware_p<pid>_owner, for as long as it lives, and removes the objects of owners whose lock
// is free. The kernel drops the lock however a process ends, and it is seen across containers
// that share /dev/shm but number their processes differently. Objects without an owner object
// (an older version's) are left alone. Readers need no grace period: a publisher that exits
// normally removes its objects at once too, and a mapping outlives the name.
constexpr const char* kShmDir = "/dev/shm";
constexpr const char* kOwnerSuffix = "_owner";

void remove_abandoned_objects() {
    std::vector<std::string> names;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(kShmDir, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::string name = it->path().filename().string();
        if (name.rfind("chudware_p", 0) == 0) names.push_back(std::move(name));
    }
    const int dir = ::open(kShmDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return;
    const auto is_ours = [&](const std::string& name) {
        struct stat st {};
        return ::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
               S_ISREG(st.st_mode) && st.st_uid == ::geteuid();
    };
    for (const std::string& owner : names) {
        const size_t digits = std::strlen("chudware_p");
        const size_t end = owner.find_first_not_of("0123456789", digits);
        if (end == digits || end == std::string::npos || end - digits > 9 ||
            owner.compare(end, std::string::npos, kOwnerSuffix) != 0 || !is_ours(owner))
            continue;
        const std::string pid = owner.substr(digits, end - digits);
        // This user's process with the same id may be an older version, which holds no lock.
        if (::kill(static_cast<pid_t>(std::stol(pid)), 0) == 0) continue;
        const int fd = ::openat(dir, owner.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) continue;
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            const std::string scope = "chudware_p" + pid + "_";
            for (const std::string& name : names)
                if (name != owner && name.rfind(scope, 0) == 0 && is_ours(name))
                    ::unlinkat(dir, name.c_str(), 0);
            ::unlinkat(dir, owner.c_str(), 0);
        }
        ::close(fd);
    }
    ::close(dir);
}

std::mutex g_owner_mu;
unsigned long g_owner_pid = 0;  // the process that holds g_owner_fd; a forked child is another
int g_owner_fd = -1;

std::string owner_object_name() {
    return "/chudware_p" + std::to_string(process_id()) + kOwnerSuffix;
}

// Before this process's first object. Without a lock publishing still works, but what a crash
// leaves behind stays.
void claim_shm_objects() {
    std::lock_guard<std::mutex> lock(g_owner_mu);
    if (g_owner_pid == process_id()) return;
    g_owner_pid = process_id();
    g_owner_fd = -1;
    remove_abandoned_objects();
    const std::string name = owner_object_name();
    // A sweep can remove the object between the open and the lock; then make a new one.
    for (int attempt = 0; attempt < 8 && g_owner_fd < 0; ++attempt) {
        const int fd = shm_open(name.c_str(), O_CREAT | O_RDWR, 0600);
        if (fd < 0) return;
        struct stat st {};
        // Shared: a process in another container can have the same id.
        if (::flock(fd, LOCK_SH) == 0 && ::fstat(fd, &st) == 0 && st.st_nlink > 0)
            g_owner_fd = fd;
        else
            ::close(fd);
    }
}

// At normal exit, after this process's objects are gone.
void disown_shm_objects() {
    std::lock_guard<std::mutex> lock(g_owner_mu);
    if (g_owner_fd < 0 || g_owner_pid != process_id()) return;
    if (::flock(g_owner_fd, LOCK_EX | LOCK_NB) == 0) shm_unlink(owner_object_name().c_str());
    ::close(g_owner_fd);
    g_owner_fd = -1;
}
#endif

std::string publish_shm(const std::string& key, const Packet& packet, Publication&) {
#if defined(__linux__)
    claim_shm_objects();
#endif
    const auto n = packet.size;
    const std::string name = shm_object_name(key);
    shm_unlink(name.c_str());
    // O_EXCL right after the unlink: an object that reappears in between belongs to a racing
    // publisher, and silently reopening it would hand out a mesh this call did not write.
    int fd = shm_open(name.c_str(), O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd < 0) return {};
    const size_t total = 8 + n;
    // ftruncate alone creates a sparse object. On Linux a small /dev/shm
    // (common in containers) can then SIGBUS on memcpy. Reserve the pages
    // first so a full tmpfs takes the ordinary file fallback.
    const bool fits = total <= static_cast<uint64_t>(std::numeric_limits<off_t>::max());
#if defined(__linux__)
    const bool sized = fits && posix_fallocate(fd, 0, static_cast<off_t>(total)) == 0;
#else
    const bool sized = fits && ftruncate(fd, static_cast<off_t>(total)) == 0;
#endif
    if (!sized) {
        close(fd);
        shm_unlink(name.c_str());
        return {};
    }
    void* view = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (view == MAP_FAILED) {
        shm_unlink(name.c_str());
        return {};
    }
    auto* p = static_cast<uint8_t*>(view);
    const uint64_t sz = static_cast<uint64_t>(n);
    std::memcpy(p, &sz, 8);
    packet.copy_to(p + 8);
    munmap(view, total);
    return uri_for_name(name);
}

bool map_shm(const std::string& name, Mapping& out, std::string& err) {
    auto impl = std::make_unique<MapImpl>();
    int fd = shm_open(name.c_str(), O_RDONLY, 0600);
    if (fd < 0) {
        err = std::string("shm_open failed: ") + std::strerror(errno) + " (" + name + ")";
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size < 8 ||
        static_cast<uintmax_t>(st.st_size) > std::numeric_limits<size_t>::max()) {
        close(fd);
        err = "shm fstat failed or empty: " + name;
        return false;
    }
    const size_t map_size = static_cast<size_t>(st.st_size);
    void* view = mmap(nullptr, map_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (view == MAP_FAILED) {
        err = std::string("mmap failed: ") + std::strerror(errno);
        return false;
    }
    uint64_t sz = 0;
    std::memcpy(&sz, view, 8);
    if (map_size < 8 || sz > map_size - 8) {
        munmap(view, map_size);
        err = "shm payload size exceeds mapping";
        return false;
    }
    impl->kind = MapImpl::Shm;
    impl->view = view;
    impl->map_size = map_size;
    out.impl = impl.release();
    out.data = static_cast<const uint8_t*>(view) + 8;
    out.size = static_cast<size_t>(sz);
    return true;
}

#endif

bool map_file(const std::string& path, Mapping& out, std::string& err,
              const std::shared_ptr<Publication>& owner) {
#ifdef _WIN32
    // The publisher can retire this packet while a separate host is still
    // reading it. The CRT's default share mode would prevent deletion and
    // strand the file. Allow deletion and finish reading from our handle.
    struct Reader {
        HANDLE file;
        ~Reader() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    } reader{CreateFileW(std::filesystem::u8path(path).c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    if (reader.file == INVALID_HANDLE_VALUE) {
        err = "cannot open " + path;
        return false;
    }
    LARGE_INTEGER length{};
    if (GetFileType(reader.file) != FILE_TYPE_DISK || !GetFileSizeEx(reader.file, &length) ||
        length.QuadPart < 0 || static_cast<uint64_t>(length.QuadPart) > std::vector<uint8_t>().max_size()) {
        err = "cannot size " + path;
        return false;
    }
    const size_t size = static_cast<size_t>(length.QuadPart);
#else
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
    if (!f) {
        err = "cannot open " + path;
        return false;
    }
    f.seekg(0, std::ios::end);
    std::streamoff n = f.tellg();
    if (n < 0 || static_cast<uintmax_t>(n) > std::vector<uint8_t>().max_size() ||
        n > std::numeric_limits<std::streamsize>::max()) {
        err = "cannot size " + path;
        return false;
    }
    f.seekg(0, std::ios::beg);
    const size_t size = static_cast<size_t>(n);
#endif
    if (owner && size != owner->size) {
        err = "published AICM file size changed";
        return false;
    }
    auto impl = std::make_unique<MapImpl>();
#ifdef _WIN32
    // A large assembly edit may borrow nearly the entire preceding display.
    // Only the publishing process can keep the file alive until unmap().
    // Independent readers still take a copy so they never block retirement.
    if (owner && size >= 1024 * 1024) {
        HANDLE mapping = CreateFileMappingW(reader.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping) {
            if (void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size)) {
                impl->kind = MapImpl::Shm;
                impl->map = mapping;
                impl->view = view;
                impl->file_owner = owner;
                out.data = static_cast<const uint8_t*>(view);
                out.size = size;
                out.impl = impl.release();
                return true;
            }
            CloseHandle(mapping);
        }
    }
#endif
    if (size) impl->heap.reset(new uint8_t[size]);
#ifdef _WIN32
    for (size_t offset = 0; offset < size; ) {
        DWORD count = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 4u << 20));
        if (!ReadFile(reader.file, impl->heap.get() + offset, chunk, &count, nullptr) || !count) {
            err = "short read on " + path;
            return false;
        }
        offset += count;
    }
#else
    if (size && !f.read(reinterpret_cast<char*>(impl->heap.get()), n)) {
        err = "short read on " + path;
        return false;
    }
#endif
    out.data = impl->heap.get();
    out.size = size;
    out.impl = impl.release();
    return true;
}

Publication::~Publication() {
#ifdef _WIN32
    if (handle) CloseHandle(handle);
#endif
    if (uri.empty()) return;
    if (!private_root.empty()) {
        unlink_private_file(private_root, uri);
    } else if (is_shm_uri(uri)) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
        const auto name = name_from_uri(uri);
        if (!name.empty()) shm_unlink(name.c_str());
#endif
    } else {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::u8path(uri), ec);
    }
}

}  // namespace

bool is_shm_uri(const std::string& uri) { return uri.rfind(kUriPrefix, 0) == 0; }

bool set_publication_root(const std::string& root, std::string& err) {
    err.clear();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_publication_root = root;
    }
    const PublicationRoot selected = publication_root();
    if (!selected.enabled) return true;
    std::string normalized;
    if (!normalize_private_root(selected.path, normalized, err)) return false;
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    const int fd = open_private_root(normalized, true, err);
    if (fd < 0) return false;
    ::close(fd);
    return true;
#else
    err = "private AICM publication requires POSIX";
    return false;
#endif
}

// Keys remain process-local, even when cell publication uses opaque file names.
static std::string doc_key_prefix(const std::string& doc_id) {
    return sanitize(doc_id) + "_r";
}

std::string key_for(const std::string& doc_id, long revision) {
    return doc_key_prefix(doc_id) + std::to_string(revision);
}

void release_all() {
    // Drop exactly the entries present at the time of the call. Teardown
    // needs no second list of keys, and never holds g_mu during OS cleanup.
    decltype(g_cache) retired;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        retired.swap(g_cache);
    }
}

namespace {
void atexit_release_all() {
    release_all();
#if defined(__linux__)
    disown_shm_objects();
#endif
}
std::once_flag g_atexit_once;
void ensure_atexit_cleanup() {
    std::call_once(g_atexit_once, [] { std::atexit(atexit_release_all); });
}
}  // namespace

static std::shared_ptr<Publication> create_publication(
    const Packet& packet, const PublicationRoot& selected,
    MappingPool& pool, uint64_t budget) {
    const auto n = packet.size;
    if (n > std::numeric_limits<size_t>::max() - 8) return {};
    auto p = std::make_shared<Publication>();
    p->size = n;
    if (selected.enabled) {
        std::string err;
        if (!normalize_private_root(selected.path, p->private_root, err)) return {};
        p->uri = publish_private_file(p->private_root, packet);
    } else {
        // A logical revision may be replaced while other revisions or
        // documents still use its previous packet. Never reuse its name.
        static std::atomic<uint64_t> sequence{0};
        const auto key = "packet_" + std::to_string(sequence.fetch_add(1));
        p->mapping = MappingCharge::reserve(pool, n + 8, budget);
        if (p->mapping) p->uri = publish_shm(key, packet, *p);
        if (p->uri.empty()) {
            p->mapping.reset();
            p->uri = publish_file(key, packet, p->private_root);
        }
    }
    return p->uri.empty() ? nullptr : p;
}

static std::string remember(const std::string& key, CacheEntry entry) {
    // Retire the previous object and do file I/O outside g_mu.
    std::shared_ptr<Publication> previous;
    const std::string uri = entry.backing->uri;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        auto& slot = g_cache[key];
        previous = std::move(slot.backing);
        slot = std::move(entry);
    }
    return uri;
}

constexpr uint64_t kMeshMappingLimit = 256ull * 1024 * 1024;

std::string publish(const std::string& key, const uint8_t* data, size_t n) {
    ensure_atexit_cleanup();
    if (!data && n) return {};
    const ByteRange part{data, n};
    auto backing = create_publication({&part, 1, n}, publication_root(), g_meshes, kMeshMappingLimit);
    if (!backing) return {};
    return remember(key, {{}, std::move(backing)});
}

static bool publication_matches(const PublicationRoot& selected,
                                const std::string& uri, const std::string& root,
                                const Packet& packet) {
    std::string err;
    if (is_shm_uri(uri)) {
        Mapping view;
        return !selected.enabled && map_shm(name_from_uri(uri), view, err) &&
               view.size == packet.size && packet.equals(view.data);
    }
#if defined(__linux__)
    std::string dir;
    if (selected.enabled) {
        if (!normalize_private_root(selected.path, dir, err)) return false;
    } else {
        dir = desktop_file_root();
    }
    return root == dir && private_file_matches(root, uri, packet);
#else
    if (selected.enabled || !root.empty()) return false;
    std::ifstream stream(std::filesystem::u8path(uri), std::ios::binary);
    char block[16384];
    for (const auto& part : packet) {
        for (size_t i = 0; i < part.size; ) {
            const auto n = std::min(sizeof(block), part.size - i);
            if (!stream.read(block, static_cast<std::streamsize>(n)) ||
                std::memcmp(block, part.data + i, n)) return false;
            i += n;
        }
    }
    return stream.peek() == std::char_traits<char>::eof() && !stream.bad();
#endif
}

// A preview may replace a revision in place. Always check producer
// identity, and verify file-backed packets even after a cache hit.
static std::string reuse_publication(const std::string& key, const PublicationRoot& selected,
                                     const std::shared_ptr<const std::vector<uint8_t>>& owned) {
    std::shared_ptr<Publication> backing;
    {
        std::lock_guard<std::mutex> lock(g_mu);
        const auto it = g_cache.find(key);
        if (it == g_cache.end() || it->second.producer.lock() != owned) return {};
        backing = it->second.backing;
        if (is_shm_uri(backing->uri)) return selected.enabled ? std::string() : backing->uri;
    }
    const ByteRange part{owned->data(), owned->size()};
    if (!publication_matches(selected, backing->uri, backing->private_root, {&part, 1, part.size}))
        return {};
    std::lock_guard<std::mutex> lock(g_mu);
    const auto it = g_cache.find(key);
    if (it == g_cache.end() || it->second.backing != backing) return {};
    return backing->uri;
}

std::string publish_study(const std::vector<uint8_t>& bytes, uint64_t mapping_budget) {
    if (bytes.empty()) return {};
    ensure_atexit_cleanup();
    const auto selected = publication_root();
    // A hash locates a candidate without holding a second copy of the plot.
    // A mismatch (including a changed file or workspace) always gets a fresh
    // key. Never replace an earlier plot that a client may still be reading.
    const auto hash = std::hash<std::string_view>{}(
        std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
    const std::string base = "overlay_" + std::to_string(hash);
    const ByteRange part{bytes.data(), bytes.size()};
    const Packet packet{&part, 1, part.size};
    // Serialize matching requests without holding the publication table lock
    // during a disk read or blocking every other study on a large file.
    static std::mutex buckets[16];
    std::lock_guard<std::mutex> publish(buckets[hash % 16]);
    for (std::size_t i = 0; ; ++i) {
        const auto key = i ? base + "_" + std::to_string(i) : base;
        std::shared_ptr<Publication> backing;
        {
            std::lock_guard<std::mutex> lock(g_mu);
            const auto it = g_cache.find(key);
            if (it != g_cache.end()) backing = it->second.backing;
        }
        if (!backing) {
            backing = create_publication(packet, selected, g_studies, mapping_budget);
            if (!backing) return {};
            return remember(key, {{}, std::move(backing)});
        }
        if (publication_matches(selected, backing->uri, backing->private_root, packet))
            return backing->uri;
    }
}

static std::string publish_mesh(const std::string& key, const Packet& packet,
                                const std::shared_ptr<const std::vector<uint8_t>>& bytes,
                                uint64_t mapping_budget) {
    ensure_atexit_cleanup();
    const auto selected = publication_root();
    if (bytes) {
        const auto reused = reuse_publication(key, selected, bytes);
        if (!reused.empty()) return reused;
    }

    // A size and short samples locate one candidate. Always verify the entire
    // published packet, including its workspace, before sharing it. Weak
    // hints keep no packet or mapping alive and have a fixed memory cost.
    struct Bucket {
        std::mutex mutex;
        size_t hint = 0;
        std::weak_ptr<Publication> recent;
    };
    static Bucket hints[64];
    const auto n = packet.size;
    const auto hint = packet.hint();
    Bucket& bucket = hints[hint % 64];
    std::lock_guard<std::mutex> lock(bucket.mutex);
    auto backing = bucket.hint == hint ? bucket.recent.lock() : nullptr;
    if (!backing || backing->size != n || !n ||
        !publication_matches(selected, backing->uri, backing->private_root, packet)) {
        backing.reset();  // Release an unrelated candidate before reserving more space.
        backing = create_publication(packet, selected, g_meshes,
                                     std::min(kMeshMappingLimit, mapping_budget));
        if (!backing) return {};
        bucket.hint = hint;
        bucket.recent = backing;
    }
    return remember(key, {bytes, std::move(backing)});
}

std::string publish_shared(const std::string& key,
                           std::shared_ptr<const std::vector<uint8_t>> bytes,
                           uint64_t mapping_budget) {
    if (!bytes) return {};
    const ByteRange part{bytes->data(), bytes->size()};
    return publish_mesh(key, {&part, 1, part.size}, bytes, mapping_budget);
}

std::string publish_ranges(const std::string& key, const std::vector<ByteRange>& ranges,
                           uint64_t mapping_budget) {
    size_t total = 0;
    for (const auto& part : ranges) {
        if ((!part.data && part.size) ||
            part.size > std::numeric_limits<size_t>::max() - 8 - total) return {};
        total += part.size;
    }
    if (!total) return {};
    return publish_mesh(key, {ranges.data(), ranges.size(), total}, {}, mapping_budget);
}

bool map(const std::string& uri, Mapping& out, std::string& err) {
    unmap(out);
    if (uri.empty()) {
        err = "empty AICM uri";
        return false;
    }

    const PublicationRoot selected = publication_root();
    std::string root;
    if (selected.enabled && !normalize_private_root(selected.path, root, err)) return false;

    // Pin immutable producer bytes, even if the revision is replaced.
    std::shared_ptr<Publication> reading;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& kv : g_cache) {
            if (kv.second.backing->uri == uri &&
                (!selected.enabled || kv.second.backing->private_root == root)) {
                auto bytes = kv.second.producer.lock();
                if (!bytes) {
                    // Keep the object alive until the OS reader has its own handle.
                    reading = kv.second.backing;
                    continue;  // another document may still own the same bytes
                }
                auto* impl = new MapImpl;
                impl->kind = MapImpl::Heap;
                impl->retained = std::move(bytes);
                out.impl = impl;
                out.data = impl->retained->data();
                out.size = impl->retained->size();
                return true;
            }
        }
    }

    if (selected.enabled) return map_private_file(root, uri, out, err, reading.get());

    if (is_shm_uri(uri)) {
        const std::string name = name_from_uri(uri);
        if (name.empty()) {
            err = "malformed aicm-shm uri";
            return false;
        }
        return map_shm(name, out, err);
    }
#if defined(__linux__)
    if (reading && !reading->private_root.empty() && reading->size >= 1024 * 1024)
        return map_private_file(reading->private_root, uri, out, err, reading.get());
#endif
    return map_file(uri, out, err, reading);
}

Mapping::~Mapping() { unmap(*this); }

void unmap(Mapping& m) {
    if (!m.impl) return;
    auto* impl = static_cast<MapImpl*>(m.impl);
#ifdef _WIN32
    if (impl->kind == MapImpl::Shm) {
        if (impl->view) UnmapViewOfFile(impl->view);
        if (impl->map) CloseHandle(impl->map);
    }
#elif !defined(__EMSCRIPTEN__)
    if (impl->kind == MapImpl::Shm && impl->view) munmap(impl->view, impl->map_size);
#endif
    delete impl;
    m.impl = nullptr;
    m.data = nullptr;
    m.size = 0;
}

void release(const std::string& key) {
    std::shared_ptr<Publication> old;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_cache.find(key);
        if (it != g_cache.end()) {
            old = std::move(it->second.backing);
            g_cache.erase(it);
        }
    }
}

void release_older_than(const std::string& doc_id, long keep_rev) {
    const std::string prefix = doc_key_prefix(doc_id);
    std::vector<std::string> drop;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& kv : g_cache) {
            const std::string& k = kv.first;
            if (k.rfind(prefix, 0) != 0) continue;
            try {
                long rev = std::stol(k.substr(prefix.size()));
                if (rev < keep_rev) drop.push_back(k);
            } catch (...) {
            }
        }
    }
    for (const auto& k : drop) release(k);
}

void release_doc(const std::string& doc_id) {
    const std::string prefix = doc_key_prefix(doc_id);
    std::vector<std::string> drop;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        for (const auto& kv : g_cache) {
            if (kv.first.rfind(prefix, 0) == 0) drop.push_back(kv.first);
        }
    }
    for (const auto& k : drop) release(k);
}

}  // namespace aicm_handoff
}  // namespace chudware
