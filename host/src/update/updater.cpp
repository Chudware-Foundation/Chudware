#include "updater.h"
#include "windows_update_helper.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <sstream>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "agent/egress.h"
#include "agent/http.h"
#include "security/integrity.h"
#include "security/mldsa65.h"
#include "security/release_keys.h"
#include "security/release_pq_keys.h"
extern "C" {
#include "util/tweetnacl.h"
}

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#include <unistd.h>
#include <cerrno>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#endif

namespace chudware::update {
namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr auto kCheckInterval = std::chrono::hours(24);
constexpr auto kInitialBackoff = std::chrono::minutes(5);
constexpr auto kMaxBackoff = std::chrono::hours(6);
// Every release publishes one signed manifest per target as a GitHub release
// asset; `latest` resolves to the newest non-prerelease release.
constexpr std::string_view kReleaseManifestBase =
    "https://github.com/Chudware-Foundation/Chudware/releases/latest/download/";

// The updater runs inside the app: its checks on a background thread, and
// applyStagedBeforeWindow on the main thread before any window exists. A file
// that cannot be deleted, a directory that cannot be made or a path that cannot
// be read must leave a stale file or a reported error behind, never an uncaught
// filesystem_error, which ends the whole process. So no throwing
// std::filesystem overload is used in this file.
void removeQuietly(const std::filesystem::path& path) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

void createDirectoriesQuietly(const std::filesystem::path& path) {
    // The file opened inside it next reports the failure.
    std::error_code ignored;
    std::filesystem::create_directories(path, ignored);
}

bool isRegularFile(const std::filesystem::path& path) {
    std::error_code ignored;
    return std::filesystem::is_regular_file(path, ignored);
}

#if defined(_WIN32)
// Antivirus opens a file for scanning when its writer or reader closes it, and
// holds it without delete sharing while it scans. A rename straight after a
// download or its verification read then fails for a moment, and for longer
// when the file is installer-sized.
bool heldByAnotherProcess(DWORD code) {
    return code == ERROR_SHARING_VIOLATION || code == ERROR_LOCK_VIOLATION ||
           code == ERROR_ACCESS_DENIED;
}
constexpr auto kHeldFilePause = std::chrono::milliseconds(100);
#endif
// How long a rename waits for a file another process holds: the small metadata
// file, which the main thread also writes before the window exists, and the
// downloaded artifact, which only the background check renames.
constexpr auto kMetadataHeldWait = std::chrono::seconds(5);
constexpr auto kArtifactHeldWait = std::chrono::seconds(30);

// Rename `from` over `to`, replacing it. On Windows a source or target that
// another process holds is tried again until `heldWait` has passed or `giveUp`
// (the updater's stop request) says to end the wait.
template <typename GiveUp>
std::error_code replaceFile(const std::filesystem::path& from, const std::filesystem::path& to,
                            std::chrono::milliseconds heldWait, GiveUp&& giveUp) {
#if defined(_WIN32)
    const auto deadline = Clock::now() + heldWait;
    while (true) {
        if (MoveFileExW(from.c_str(), to.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return {};
        const DWORD code = GetLastError();
        if (!heldByAnotherProcess(code) || Clock::now() >= deadline || giveUp())
            return std::error_code(static_cast<int>(code), std::system_category());
        std::this_thread::sleep_for(kHeldFilePause);
    }
#else
    (void)heldWait;
    (void)giveUp;
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    return ec;
#endif
}

struct SemVer {
    std::uint64_t major = 0, minor = 0, patch = 0;
    std::vector<std::string> prerelease;
};

bool parseNumber(std::string_view value, std::uint64_t& out) {
    if (value.empty() || (value.size() > 1 && value.front() == '0')) return false;
    out = 0;
    for (const char c : value) {
        if (c < '0' || c > '9') return false;
        const unsigned digit = static_cast<unsigned>(c - '0');
        if (out > (UINT64_MAX - digit) / 10) return false;
        out = out * 10 + digit;
    }
    return true;
}

bool validIdentifier(std::string_view value, bool prerelease) {
    if (value.empty()) return false;
    bool numeric = true;
    for (const char c : value) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-')) return false;
        numeric = numeric && c >= '0' && c <= '9';
    }
    return !(prerelease && numeric && value.size() > 1 && value.front() == '0');
}

std::optional<SemVer> parseVersion(std::string_view value) {
    const std::size_t plus = value.find('+');
    std::string_view coreAndPre = value.substr(0, plus);
    if (plus != std::string_view::npos) {
        std::string_view build = value.substr(plus + 1);
        while (!build.empty()) {
            const std::size_t dot = build.find('.');
            if (!validIdentifier(build.substr(0, dot), false)) return std::nullopt;
            if (dot == std::string_view::npos) break;
            build.remove_prefix(dot + 1);
        }
    }
    SemVer out;
    const std::size_t dash = coreAndPre.find('-');
    std::string_view core = coreAndPre.substr(0, dash);
    std::array<std::uint64_t*, 3> numbers{&out.major, &out.minor, &out.patch};
    for (std::size_t i = 0; i < numbers.size(); ++i) {
        const std::size_t dot = core.find('.');
        const std::string_view part = core.substr(0, dot);
        if (!parseNumber(part, *numbers[i])) return std::nullopt;
        if (i < 2) {
            if (dot == std::string_view::npos) return std::nullopt;
            core.remove_prefix(dot + 1);
        } else if (dot != std::string_view::npos) {
            return std::nullopt;
        }
    }
    if (dash != std::string_view::npos) {
        std::string_view pre = coreAndPre.substr(dash + 1);
        while (!pre.empty()) {
            const std::size_t dot = pre.find('.');
            const std::string_view part = pre.substr(0, dot);
            if (!validIdentifier(part, true)) return std::nullopt;
            out.prerelease.emplace_back(part);
            if (dot == std::string_view::npos) break;
            pre.remove_prefix(dot + 1);
        }
        if (out.prerelease.empty()) return std::nullopt;
    }
    return out;
}

bool isNumeric(std::string_view value) {
    return !value.empty() && std::all_of(value.begin(), value.end(),
        [](char c) { return c >= '0' && c <= '9'; });
}

int compareParsed(const SemVer& lhs, const SemVer& rhs) {
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 3> numbers{{
        {lhs.major, rhs.major}, {lhs.minor, rhs.minor}, {lhs.patch, rhs.patch}}};
    for (const auto [a, b] : numbers) {
        if (a != b) return a < b ? -1 : 1;
    }
    if (lhs.prerelease.empty() != rhs.prerelease.empty())
        return lhs.prerelease.empty() ? 1 : -1;
    const std::size_t count = std::min(lhs.prerelease.size(), rhs.prerelease.size());
    for (std::size_t i = 0; i < count; ++i) {
        const std::string& a = lhs.prerelease[i];
        const std::string& b = rhs.prerelease[i];
        if (a == b) continue;
        const bool an = isNumeric(a), bn = isNumeric(b);
        if (an != bn) return an ? -1 : 1;
        if (an) {
            if (a.size() != b.size()) return a.size() < b.size() ? -1 : 1;
        }
        return a < b ? -1 : 1;
    }
    if (lhs.prerelease.size() == rhs.prerelease.size()) return 0;
    return lhs.prerelease.size() < rhs.prerelease.size() ? -1 : 1;
}

// Small allocation-free SHA-256. Update artifacts are streamed from disk; no
// cryptographic library or whole-artifact buffer is introduced into the host.
class Sha256 {
public:
    void update(const unsigned char* bytes, std::size_t count) {
        total_ += count;
        while (count) {
            const std::size_t take = std::min(count, block_.size() - used_);
            std::memcpy(block_.data() + used_, bytes, take);
            used_ += take;
            bytes += take;
            count -= take;
            if (used_ == block_.size()) {
                transform(block_.data());
                used_ = 0;
            }
        }
    }

    std::array<unsigned char, 32> finish() {
        const std::uint64_t bits = total_ * 8;
        block_[used_++] = 0x80;
        if (used_ > 56) {
            std::fill(block_.begin() + static_cast<std::ptrdiff_t>(used_), block_.end(), 0);
            transform(block_.data());
            used_ = 0;
        }
        std::fill(block_.begin() + static_cast<std::ptrdiff_t>(used_), block_.begin() + 56, 0);
        for (int i = 0; i < 8; ++i)
            block_[63 - i] = static_cast<unsigned char>(bits >> (i * 8));
        transform(block_.data());
        std::array<unsigned char, 32> out{};
        for (std::size_t i = 0; i < state_.size(); ++i) {
            out[i * 4] = static_cast<unsigned char>(state_[i] >> 24);
            out[i * 4 + 1] = static_cast<unsigned char>(state_[i] >> 16);
            out[i * 4 + 2] = static_cast<unsigned char>(state_[i] >> 8);
            out[i * 4 + 3] = static_cast<unsigned char>(state_[i]);
        }
        return out;
    }

private:
    static std::uint32_t rotate(std::uint32_t value, unsigned count) {
        return (value >> count) | (value << (32 - count));
    }
    void transform(const unsigned char* input) {
        static constexpr std::array<std::uint32_t, 64> k{{
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2}};
        std::uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (static_cast<std::uint32_t>(input[i * 4]) << 24) |
                   (static_cast<std::uint32_t>(input[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(input[i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(input[i * 4 + 3]);
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a,b,c,d,e,f,g,h] = std::array<std::uint32_t,8>{state_[0],state_[1],state_[2],state_[3],state_[4],state_[5],state_[6],state_[7]};
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t s1 = rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25);
            const std::uint32_t choice = (e & f) ^ (~e & g);
            const std::uint32_t t1 = h + s1 + choice + k[i] + w[i];
            const std::uint32_t s0 = rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = s0 + majority;
            h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        state_[0]+=a; state_[1]+=b; state_[2]+=c; state_[3]+=d;
        state_[4]+=e; state_[5]+=f; state_[6]+=g; state_[7]+=h;
    }

    std::array<std::uint32_t, 8> state_{{0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                         0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}};
    std::array<unsigned char, 64> block_{};
    std::size_t used_ = 0;
    std::uint64_t total_ = 0;
};

std::string hexDigest(const std::array<unsigned char, 32>& digest) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out(64, '0');
    for (std::size_t i = 0; i < digest.size(); ++i) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 15];
    }
    return out;
}

std::vector<unsigned char> decodeBase64(std::string_view value) {
    auto cv = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    if (value.empty() || value.size() % 4 != 0) return {};
    std::vector<unsigned char> out;
    out.reserve(value.size() / 4 * 3);
    for (std::size_t i = 0; i < value.size(); i += 4) {
        int a = cv(value[i]), b = cv(value[i + 1]);
        int c = value[i + 2] == '=' ? -2 : cv(value[i + 2]);
        int d = value[i + 3] == '=' ? -2 : cv(value[i + 3]);
        if (a < 0 || b < 0 || c == -1 || d == -1 || (c == -2 && d != -2) ||
            (i + 4 != value.size() && (c == -2 || d == -2))) return {};
        const std::uint32_t word = (static_cast<std::uint32_t>(a) << 18) |
            (static_cast<std::uint32_t>(b) << 12) |
            (static_cast<std::uint32_t>(c < 0 ? 0 : c) << 6) |
            static_cast<std::uint32_t>(d < 0 ? 0 : d);
        out.push_back(static_cast<unsigned char>(word >> 16));
        if (c >= 0) out.push_back(static_cast<unsigned char>(word >> 8));
        if (d >= 0) out.push_back(static_cast<unsigned char>(word));
    }
    return out;
}

// NUL-joined, domain-separated preimage; the shape every signer and verifier
// recomputes (contracts/update_manifest.md).
std::string joinPreimage(std::initializer_list<std::string_view> fields) {
    std::string preimage;
    for (const std::string_view field : fields) {
        if (!preimage.empty()) preimage.push_back('\0');
        preimage.append(field.data(), field.size());
    }
    return preimage;
}

bool signatureValid(const Manifest& manifest) {
    const auto* key = security::release::findKey(manifest.keyId);
    const std::vector<unsigned char> signature = decodeBase64(manifest.signature);
    if (!key || signature.size() != crypto_sign_BYTES || manifest.sha256.size() != 64)
        return false;

    const std::string preimage = joinPreimage({"chudware-artifact-v1", manifest.keyId,
        manifest.version, manifest.platform, manifest.arch, manifest.sha256});
    std::vector<unsigned char> signedMessage(signature.size() + preimage.size());
    std::copy(signature.begin(), signature.end(), signedMessage.begin());
    std::copy(preimage.begin(), preimage.end(), signedMessage.begin() + signature.size());
    std::vector<unsigned char> opened(signedMessage.size());
    unsigned long long openedLength = 0;
    return crypto_sign_open(opened.data(), &openedLength, signedMessage.data(),
                            static_cast<unsigned long long>(signedMessage.size()),
                            key->publicKey.data()) == 0 &&
           openedLength == preimage.size() &&
           std::equal(opened.begin(), opened.begin() + static_cast<std::ptrdiff_t>(openedLength),
                      preimage.begin());
}

// The ML-DSA-65 preimage names both key ids, so the post-quantum signature
// binds the exact hybrid pair as well as the artifact identity and digest.
bool pqSignatureValid(const Manifest& manifest) {
    const auto* key = security::release::findPqKey(manifest.pqKeyId);
    if (!key || manifest.sha256.size() != 64) return false;
    const std::vector<unsigned char> publicKey = decodeBase64(key->publicKeyBase64);
    const std::vector<unsigned char> signature = decodeBase64(manifest.pqSignature);
    const std::string preimage = joinPreimage({"chudware-artifact-pq-v1", manifest.keyId,
        manifest.pqKeyId, manifest.version, manifest.platform, manifest.arch, manifest.sha256});
    return security::mldsa65::verify(
        publicKey.data(), publicKey.size(),
        reinterpret_cast<const unsigned char*>(preimage.data()), preimage.size(),
        signature.data(), signature.size());
}

// Empty when the hybrid half is acceptable, otherwise the rejection reason.
std::string pqRejection(const Manifest& manifest) {
    if (!security::release::hybridRequired()) return {};
    if (manifest.pqKeyId.empty() || manifest.pqSignature.empty())
        return "ML-DSA-65 signature is missing";
    if (!security::release::findPqKey(manifest.pqKeyId))
        return "ML-DSA-65 release key id is unknown";
    if (!pqSignatureValid(manifest)) return "ML-DSA-65 signature is invalid";
    return {};
}

std::string platformName() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

std::string architectureName() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "arm64";
#else
    return "x86_64";
#endif
}

std::string artifactName(const std::string& version) {
#if defined(_WIN32)
    return "Chudware-Setup-" + version + "-x86_64.exe";
#elif defined(__APPLE__)
    return "Chudware-" + version + "-macos-" + architectureName() + ".zip";
#else
    return "Chudware-" + version + "-linux-x86_64.AppImage";
#endif
}

bool manifestFromJson(const std::string& body, Manifest& out, std::string& error) {
    try {
        const json value = json::parse(body);
        out.version = value.at("version").get<std::string>();
        // Legacy min_supported metadata is ignored; releases cannot disable CAD.
        out.platform = value.at("platform").get<std::string>();
        out.arch = value.at("arch").get<std::string>();
        out.keyId = value.at("key_id").get<std::string>();
        out.sha256 = value.at("sha256").get<std::string>();
        out.size = value.at("size").get<std::uint64_t>();
        out.signature = value.at("signature").get<std::string>();
        out.pqKeyId = value.value("pq_key_id", std::string());
        out.pqSignature = value.value("pq_signature", std::string());
        out.notesUrl = value.at("notes_url").get<std::string>();
        out.url = value.value("url", std::string());
        if (!parseVersion(out.version) ||
            out.platform != platformName() || out.arch != architectureName() ||
            out.keyId.empty() || out.sha256.size() != 64 || out.size == 0 ||
            out.signature.empty())
            throw std::runtime_error("invalid manifest fields or target identity");
        if (!std::all_of(out.sha256.begin(), out.sha256.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            })) throw std::runtime_error("invalid manifest digest");
        if (!security::release::findKey(out.keyId))
            throw std::runtime_error("unknown release key id");
        if (security::release::hybridRequired()) {
            if (out.pqKeyId.empty() || out.pqSignature.empty())
                throw std::runtime_error("ML-DSA-65 signature is missing");
            if (!security::release::findPqKey(out.pqKeyId))
                throw std::runtime_error("unknown ML-DSA-65 release key id");
        }
        return true;
    } catch (const std::exception& exc) {
        error = std::string("invalid release manifest: ") + exc.what();
        return false;
    }
}

bool canReplaceInstall(const std::filesystem::path& executable) {
#if defined(_WIN32)
    (void)executable;
    return true;
#else
    std::filesystem::path installed = executable;
#if defined(__linux__)
    if (const char* appImage = std::getenv("APPIMAGE"); appImage && *appImage)
        installed = appImage;
#elif defined(__APPLE__)
    installed = executable.parent_path().parent_path().parent_path();
#endif
    if (installed.empty()) return false;
    const auto marker = installed.parent_path() /
        (".chudware-update-write-" + std::to_string(static_cast<long long>(::getpid())));
    std::ofstream out(marker, std::ios::binary | std::ios::trunc);
    const bool ok = static_cast<bool>(out);
    out.close();
    std::error_code ec;
    std::filesystem::remove(marker, ec);
    return ok;
#endif
}

#if !defined(_WIN32)
bool runExtractor(const std::filesystem::path& artifact,
                  const std::filesystem::path& destination,
                  std::string& error) {
    const pid_t child = ::fork();
    if (child < 0) {
        error = "could not start update payload inspector: " + std::string(std::strerror(errno));
        return false;
    }
    if (child == 0) {
#if defined(__APPLE__)
        ::execl("/usr/bin/ditto", "ditto", "-x", "-k", artifact.c_str(),
                destination.c_str(), static_cast<char*>(nullptr));
#else
        if (::chdir(destination.c_str()) == 0) {
            ::execl(artifact.c_str(), artifact.c_str(), "--appimage-extract",
                    static_cast<char*>(nullptr));
        }
#endif
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        error = "waiting for update payload inspector failed: " + std::string(std::strerror(errno));
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = "update artifact could not be safely inspected";
        return false;
    }
    return true;
}

bool verifyInnerPayload(const std::filesystem::path& artifact, const Manifest& outer,
                        std::string& error) {
    std::error_code ec;
    const auto base = std::filesystem::temp_directory_path(ec) /
        ("chudware-update-inspect-" + std::to_string(static_cast<long long>(::getpid())) +
         "-" + std::to_string(Clock::now().time_since_epoch().count()));
    if (ec || !std::filesystem::create_directory(base, ec)) {
        error = "could not create private update inspection directory: " + ec.message();
        return false;
    }
    (void)::chmod(base.c_str(), 0700);
    struct Cleanup {
        std::filesystem::path path;
        ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    } cleanup{base};

#if !defined(__APPLE__)
    // On Linux the artifact IS the extractor: --appimage-extract is implemented
    // by the AppImage runtime inside the file, so it has to be executable. A
    // streamed download lands 0644, which made ::execl fail and rejected every
    // real update as "could not be safely inspected". The bytes have already
    // passed size, SHA-256 and Ed25519 verification here, so only the mode
    // changes, and 0700 keeps the staged artifact private to this user.
    if (::chmod(artifact.c_str(), 0700) != 0) {
        error = "could not prepare the update artifact for inspection: " +
                std::string(std::strerror(errno));
        return false;
    }
#endif

    if (!runExtractor(artifact, base, error)) return false;
#if defined(__APPLE__)
    const auto root = base / "Chudware.app";
#else
    const auto root = base / "squashfs-root";
#endif
    const auto manifest = root / "payload-manifest.v1.json";
    const auto signature = root / "payload-manifest.v1.sig";
    if (!std::filesystem::is_directory(root, ec) ||
        !isRegularFile(manifest) || !isRegularFile(signature)) {
        error = "update artifact does not contain a signed payload manifest";
        return false;
    }
    const security::IntegrityResult result = security::verifyPayloadManifest(
        root, manifest, signature, security::VerifyMode::Full);
    if (!result.ok) {
        error = "inner payload integrity failed (" +
            std::string(security::integrityReasonName(result.reason)) + "): " + result.detail;
        return false;
    }
    try {
        const json inner = json::parse(std::ifstream(manifest));
        if (inner.at("version").get<std::string>() != outer.version ||
            inner.at("platform").get<std::string>() != outer.platform ||
            inner.at("arch").get<std::string>() != outer.arch ||
            inner.at("key_id").get<std::string>() != outer.keyId) {
            error = "inner payload identity does not match outer release metadata";
            return false;
        }
    } catch (const std::exception&) {
        error = "inner payload identity is malformed";
        return false;
    }
    return true;
}
#endif

}  // namespace

std::string releaseManifestUrl(std::string_view platform, std::string_view arch) {
    std::string url(kReleaseManifestBase);
    url.append("update-").append(platform).append("-").append(arch).append(".json");
    return url;
}

std::string manifestUrl() {
    const char* endpoint = std::getenv("CHUDWARE_UPDATE_MANIFEST_URL");
    return endpoint && *endpoint ? std::string(endpoint)
                                 : releaseManifestUrl(platformName(), architectureName());
}

int compareVersions(const std::string& lhs, const std::string& rhs) {
    const auto a = parseVersion(lhs), b = parseVersion(rhs);
    if (!a || !b) return a ? 1 : b ? -1 : 0;
    return compareParsed(*a, *b);
}

struct Updater::Impl {
    mutable std::mutex mutex;
    std::condition_variable wake;
    std::thread worker;
    bool configured = false;
    bool running = false;
    bool stopping = false;
    bool forceCheck = false;
    std::string currentVersion;
    std::filesystem::path dataDir;
    std::filesystem::path executablePath;
    Snapshot status;
    std::unordered_set<std::string> reported;
    bool restart = false;
    std::filesystem::path restartDocument;
    StoreApi store;            // set only in the Microsoft Store version
    bool storeReady = false;   // the Store has an update to install
    std::string storeVersion;

    std::filesystem::path updateDir() const { return dataDir / "updates"; }
    // Written by the installer too (packaging/windows/chudware.iss).
    std::filesystem::path checksOffPath() const { return dataDir / "update-checks-off"; }
    bool automaticChecks() const {
        std::error_code ec;
        return !std::filesystem::exists(checksOffPath(), ec) && !Updater::automaticChecksLockedOff();
    }
    std::filesystem::path reportsPath() const { return updateDir() / "reported-rejections.txt"; }
    std::filesystem::path stagedMetadata() const { return updateDir() / "staged.json"; }

    void setStatus(State state, const Manifest* manifest, std::string message,
                   std::string url = {}) {
        std::lock_guard<std::mutex> lock(mutex);
        status.state = state;
        if (manifest) status.version = manifest->version;
        status.message = std::move(message);
        status.downloadUrl = std::move(url);
        status.percent = -1;
    }

    void setProgress(std::uint64_t written, std::uint64_t total) {
        const int percent = total ? static_cast<int>(written * 100 / total) : -1;
        std::lock_guard<std::mutex> lock(mutex);
        status.percent = percent;
    }

    static std::string readyMessage(const std::string& version) {
        return (version.empty() ? "An update" : "Update " + version) +
               " is ready. Restart Chudware when you finish your work to install it.";
    }

    // The update waiting to be installed, or null.
    json stagedUpdate() const {
        std::ifstream in(stagedMetadata());
        json value = json::parse(in, nullptr, false);
        if (!value.is_object() || value.value("state", "") != "staged") return nullptr;
        return value;
    }

    // Shows the staged update, if there is one: "Restart to update" stays on offer through a
    // failed check, and an update that is already here is never downloaded again. Every byte
    // is verified again before it is installed, so the size is enough here.
    bool showStaged(const Manifest* offered = nullptr) {
        if (store.check) return showStoreUpdate();
        try {
            const json value = stagedUpdate();
            if (!value.is_object()) return false;
            Manifest staged;
            staged.version = value.at("version").get<std::string>();
            if (compareVersions(staged.version, currentVersion) <= 0) return false;
            if (offered && (offered->version != staged.version ||
                            offered->sha256 != value.at("sha256").get<std::string>()))
                return false;
            std::error_code ec;
            const auto size = std::filesystem::file_size(
                updateDir() / value.at("artifact").get<std::string>(), ec);
            if (ec || size != value.at("size").get<std::uint64_t>()) return false;
            setStatus(State::Staged, &staged, value.value("install_failed", false)
                ? "Update " + staged.version + " could not be installed last time. Restart Chudware to try again."
                : readyMessage(staged.version));
            return true;
        } catch (const json::exception&) {
            return false;
        }
    }

    bool showStoreUpdate() {
        if (!storeReady) return false;
        Manifest offered;
        offered.version = storeVersion;
        setStatus(State::Staged, &offered, readyMessage(storeVersion));
        return true;
    }

    bool checkStore() {
        if (agent::network_locked()) {
            storeReady = false;
            setStatus(State::Idle, nullptr, agent::kEgressBlocked);
            return true;
        }
        StoreOffer offer;
        std::string error;
        if (!store.check(offer, error)) {
            setStatus(State::Error, nullptr, error);
            return false;
        }
        if (!offer.available) {
            storeReady = false;
            setStatus(State::Current, nullptr, "Chudware is up to date");
            return true;
        }
        Manifest manifest;
        manifest.version = offer.version;
        setStatus(State::Downloading, &manifest, "Downloading the update");
        // Without a download the restart does it, so the update is on offer either way.
        if (!store.download([this](int percent) { setProgress(percent, 100); },
                            [this] { return stopRequested(); }, error))
            std::fprintf(stderr, "[update] not downloaded in advance: %s\n", error.c_str());
        if (stopRequested()) return true;
        storeReady = true;
        storeVersion = offer.version;
        return showStoreUpdate();
    }

    // Installers and partial downloads of other versions, each several hundred MB.
    void removeOtherDownloads(std::initializer_list<std::filesystem::path> keep) {
        std::error_code ec;
        std::vector<std::filesystem::path> stale;
        for (std::filesystem::directory_iterator it(updateDir(), ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().filename().string().rfind("Chudware-", 0) == 0 &&
                isRegularFile(it->path()) &&
                std::find(keep.begin(), keep.end(), it->path()) == keep.end())
                stale.push_back(it->path());
        }
        for (const auto& path : stale) removeQuietly(path);
    }

    bool stopRequested() const {
        std::lock_guard<std::mutex> lock(mutex);
        return stopping;
    }

    void loadReports() {
        reported.clear();
        std::ifstream in(reportsPath());
        std::string line;
        while (std::getline(in, line)) if (!line.empty()) reported.insert(line);
    }

    bool reportOnce(const Manifest& manifest, const std::string& message) {
        const std::string fingerprint = manifest.keyId + ":" + manifest.sha256 + ":" + manifest.signature;
        std::lock_guard<std::mutex> lock(mutex);
        if (!reported.insert(fingerprint).second) return false;
        createDirectoriesQuietly(updateDir());
        std::ofstream out(reportsPath(), std::ios::app);
        out << fingerprint << '\n';
        ++status.reportSerial;
        status.message = message;
        std::fprintf(stderr, "[update] rejected %s: %s\n",
                     manifest.version.c_str(), message.c_str());
        return true;
    }

    bool verifyFile(const Manifest& manifest, const std::filesystem::path& path,
                    std::string& error, bool eraseOnFailure) {
        // The read stream lives in its own scope so it is CLOSED before the
        // erase below. Windows refuses to delete an open file, so a corrupt
        // artifact was correctly rejected and then left on disk — verification
        // worked and cleanup silently did not. POSIX allows unlinking an open
        // file, which is why Linux never showed it.
        {
            std::ifstream in(path, std::ios::binary);
            if (!in) {
                error = "downloaded update could not be opened";
            } else {
                Sha256 sha;
                std::uint64_t size = 0;
                // Stay well below Windows' default 1 MiB thread stack; the former 1 MiB
                // buffer overflowed the stack in the function prologue before any read.
                std::array<unsigned char, 64 * 1024> buffer{};
                while (in) {
                    in.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
                    const std::streamsize count = in.gcount();
                    if (count > 0) {
                        sha.update(buffer.data(), static_cast<std::size_t>(count));
                        size += static_cast<std::uint64_t>(count);
                    }
                }
                if (in.bad()) error = "downloaded update could not be read";
                else if (size != manifest.size) error = "downloaded update size does not match manifest";
                else {
                    const std::string digest = hexDigest(sha.finish());
                    if (digest != manifest.sha256)
                        error = "downloaded update SHA-256 does not match manifest";
                    else if (!security::release::findKey(manifest.keyId))
                        error = "downloaded update release key id is unknown";
                    else if (!signatureValid(manifest))
                        error = "downloaded update Ed25519 identity signature is invalid";
                    else if (const std::string pq = pqRejection(manifest); !pq.empty())
                        error = "downloaded update " + pq;
                    else
                        return true;
                }
            }
        }
        if (eraseOnFailure) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
        reportOnce(manifest, error);
        return false;
    }

    bool writeMetadataAtomic(json value, std::string& error) {
        const auto temporary = stagedMetadata().string() + ".tmp";
        {
            std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
            out << value.dump();
            if (!out) {
                error = "could not persist verified update metadata";
                removeQuietly(temporary);
                return false;
            }
        }
        // configure() calls this with the mutex held, so the wait is bounded by
        // time alone and never asks stopRequested().
        const std::error_code ec = replaceFile(temporary, stagedMetadata(), kMetadataHeldWait,
                                               [] { return false; });
        if (ec) {
            removeQuietly(temporary);
            error = "could not atomically persist update metadata: " + ec.message();
            return false;
        }
        return true;
    }

    bool writeStagedMetadata(const Manifest& manifest, const std::filesystem::path& artifact,
                             std::string& error) {
        const json value = {{"state", "staged"}, {"version", manifest.version},
            {"platform", manifest.platform}, {"arch", manifest.arch},
            {"key_id", manifest.keyId}, {"sha256", manifest.sha256},
            {"size", manifest.size}, {"signature", manifest.signature},
            {"pq_key_id", manifest.pqKeyId}, {"pq_signature", manifest.pqSignature},
            {"notes_url", manifest.notesUrl}, {"url", manifest.url},
            {"artifact", artifact.filename().string()}};
        return writeMetadataAtomic(value, error);
    }

    bool verifyAndStage(const Manifest& manifest, const std::filesystem::path& downloaded,
                        std::string& error) {
        const auto current = parseVersion(currentVersion);
        const auto target = parseVersion(manifest.version);
        if (!current || !target || compareParsed(*target, *current) <= 0) {
            error = "update target must be a strict semantic-version upgrade";
            removeQuietly(downloaded);
            reportOnce(manifest, error);
            return false;
        }
        if (!verifyFile(manifest, downloaded, error, true)) return false;
#if !defined(_WIN32)
        // Developer unit fixtures intentionally exercise only the outer artifact
        // signature. Network downloads and every production build must carry a
        // complete, inspectable signed payload.
#ifdef CHUDWARE_DEVELOPER_BUILD
        const bool requireInnerPayload = !manifest.url.empty();
#else
        constexpr bool requireInnerPayload = true;
#endif
        if (requireInnerPayload && !verifyInnerPayload(downloaded, manifest, error)) {
            removeQuietly(downloaded);
            reportOnce(manifest, error);
            return false;
        }
#endif
        createDirectoriesQuietly(updateDir());
        const auto staged = updateDir() / artifactName(manifest.version);
        if (downloaded != staged) {
            const std::error_code ec = replaceFile(downloaded, staged, kArtifactHeldWait,
                                                   [this] { return stopRequested(); });
            if (ec) {
                error = "could not atomically stage verified update: " + ec.message();
                removeQuietly(downloaded);
                return false;
            }
        }
        if (!writeStagedMetadata(manifest, staged, error)) {
            removeQuietly(staged);
            return false;
        }
        removeOtherDownloads({staged});
        setStatus(State::Staged, &manifest, readyMessage(manifest.version));
        return true;
    }

#if !defined(_WIN32)
    struct CurlSink {
        std::ofstream* out = nullptr;
        std::uint64_t written = 0;
        std::uint64_t maximum = 0;
        bool overflow = false;
        Impl* owner = nullptr;
    };
    static std::size_t curlWrite(char* data, std::size_t size, std::size_t count, void* opaque) {
        auto& sink = *static_cast<CurlSink*>(opaque);
        const std::size_t bytes = size * count;
        if (bytes > sink.maximum - sink.written) {
            sink.overflow = true;
            return 0;
        }
        sink.out->write(data, static_cast<std::streamsize>(bytes));
        if (!*sink.out) return 0;
        sink.written += bytes;
        sink.owner->setProgress(sink.written, sink.maximum);
        return bytes;
    }
    static int curlProgress(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<CurlSink*>(opaque)->owner->stopRequested() ? 1 : 0;
    }
#endif

    // Streams the artifact into `destination`, continuing a partial file an earlier attempt
    // left there (a dropped connection, or the app closed). verifyFile() hashes the whole
    // file afterwards, so nothing about the partial file is trusted.
    bool download(const Manifest& manifest, const std::filesystem::path& destination,
                  std::string& error) {
        createDirectoriesQuietly(destination.parent_path());
        std::uint64_t have = 0;
        {
            std::error_code ec;
            const auto size = std::filesystem::file_size(destination, ec);
            if (!ec && size == manifest.size) return true;
            if (!ec && size < manifest.size) have = size;
        }
        std::ofstream out(destination, std::ios::binary | (have ? std::ios::app : std::ios::trunc));
        if (!out) {
            error = "could not create temporary update download";
            return false;
        }
        if (!agent::egress_allowed(manifest.url)) { error = agent::kEgressBlocked; return false; }
#if defined(_WIN32)
        // WinHTTP streaming implementation is kept local so an installer-sized
        // artifact is never accumulated in memory by agent::http_get.
        auto widen = [](const std::string& value) {
            const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                              static_cast<int>(value.size()), nullptr, 0);
            std::wstring result(n > 0 ? static_cast<std::size_t>(n) : 0, L'\0');
            if (n > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                           static_cast<int>(value.size()), result.data(), n);
            return result;
        };
        struct Handle { HINTERNET h = nullptr; ~Handle(){ if(h) WinHttpCloseHandle(h); }
                        operator HINTERNET() const { return h; } };
        const std::wstring url = widen(manifest.url);
        URL_COMPONENTS uc{}; uc.dwStructSize = sizeof(uc); uc.dwSchemeLength = uc.dwHostNameLength =
            uc.dwUrlPathLength = uc.dwExtraInfoLength = static_cast<DWORD>(-1);
        if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
            error = "WinHttpCrackUrl failed"; return false;
        }
        if (uc.nScheme != INTERNET_SCHEME_HTTPS) {
            error = "update artifact URL must use HTTPS";
            return false;
        }
        std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
        std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
        if (uc.dwExtraInfoLength) path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
        Handle session{WinHttpOpen(L"chudware-updater/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
        Handle connection{session ? WinHttpConnect(session, host.c_str(), uc.nPort, 0) : nullptr};
        Handle request{connection ? WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr};
        // WinHTTP follows the release-asset redirect to GitHub's object storage
        // by default and refuses any HTTPS-to-HTTP downgrade on the way.
        const std::wstring range = have ? L"Range: bytes=" + std::to_wstring(have) + L"-" : L"";
        if (!session || !connection || !request ||
            !WinHttpSendRequest(request, have ? range.c_str() : WINHTTP_NO_ADDITIONAL_HEADERS,
                                have ? static_cast<DWORD>(-1) : 0,
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request, nullptr)) {
            error = "WinHTTP update download failed"; return false;
        }
        DWORD status = 0, statusSize = sizeof(status);
        if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                 WINHTTP_NO_HEADER_INDEX) ||
            (status != 200 && !(have && status == 206))) {
            error = "update download returned HTTP " + std::to_string(status);
            out.close();
            removeQuietly(destination);
            return false;
        }
        if (have && status == 200) {  // the server sent the whole file instead of the rest
            out.close();
            out.open(destination, std::ios::binary | std::ios::trunc);
            have = 0;
        }
        std::uint64_t written = have;
        while (!stopRequested()) {
            DWORD available = 0;
            if (!WinHttpQueryDataAvailable(request, &available)) { error = "WinHTTP read failed"; return false; }
            if (!available) break;
            std::vector<char> chunk(std::min<DWORD>(available, 1024 * 1024));
            DWORD got = 0;
            if (!WinHttpReadData(request, chunk.data(), static_cast<DWORD>(chunk.size()), &got)) {
                error = "WinHTTP read failed"; return false;
            }
            if (written + got > manifest.size) {
                error = "integrity: downloaded update exceeds manifest size";
                return false;
            }
            out.write(chunk.data(), got); written += got;
            setProgress(written, manifest.size);
        }
        if (stopRequested()) { error = "update download cancelled"; return false; }
        if (written < manifest.size) { error = "the connection closed early"; return false; }
#else
        CURL* curl = curl_easy_init();
        if (!curl) { error = "libcurl initialization failed"; return false; }
        CurlSink sink{&out, have, manifest.size, false, this};
        curl_easy_setopt(curl, CURLOPT_URL, manifest.url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "chudware-updater/1");
        // GitHub answers a release-asset URL with a redirect to its object
        // storage. Integrity rests on the size, SHA-256 and Ed25519 checks, not
        // on the serving origin; redirects stay HTTPS-only.
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 3L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
        // Give up on a stalled transfer, not on a slow one: a fixed time limit made this
        // several-hundred-MB file impossible to get below about 10 Mbit/s.
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);  // never save an error page
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(have));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &curlWrite);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, &curlProgress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &sink);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
        curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
        // The packaged libcurl knows only its build machine's certificate path.
        if (const char* bundle = std::getenv("SSL_CERT_FILE"); bundle && *bundle)
            curl_easy_setopt(curl, CURLOPT_CAINFO, bundle);
        const CURLcode rc = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_cleanup(curl);
        if (rc != CURLE_OK || status < 200 || status >= 300) {
            error = sink.overflow
                ? "integrity: downloaded update exceeds manifest size"
                : status >= 300 ? "update download returned HTTP " + std::to_string(status)
                                : curl_easy_strerror(rc);
            out.close();
            // Keep what a dropped connection already delivered. Start over when the server
            // refused the request or cannot continue a file.
            if (sink.overflow || status >= 300 || rc == CURLE_RANGE_ERROR) removeQuietly(destination);
            return false;
        }
#endif
        out.close();
        if (!out) {
            error = "writing temporary update download failed";
            removeQuietly(destination);
            return false;
        }
        return true;
    }

    bool checkOnce() {
        std::string version;
        std::filesystem::path executable;
        {
            std::lock_guard<std::mutex> lock(mutex);
            version = currentVersion;
            executable = executablePath;
        }
        if (!agent::egress_allowed(manifestUrl())) {
            setStatus(State::Idle, nullptr, agent::kEgressBlocked);
            return true;
        }
        const auto response = agent::http_get(manifestUrl(), {}, 8000);
        if (response.status == 404) {
            // No release manifest for this target has been published. That is
            // "nothing newer exists", not a failure: never surface an HTTP
            // status to the user for it.
            setStatus(State::Current, nullptr, "Chudware is up to date");
            return true;
        }
        if (response.status != 200) {
            setStatus(State::Error, nullptr, response.status
                ? "Update check returned HTTP " + std::to_string(response.status)
                : "Update check failed: " + response.error);
            return false;
        }
        Manifest manifest;
        std::string error;
        if (!manifestFromJson(response.body, manifest, error)) {
            setStatus(State::Error, nullptr, error);
            return false;
        }
        if (compareVersions(version, manifest.version) >= 0) {
            setStatus(State::Current, &manifest, "Chudware is up to date");
            return true;
        } else {
            setStatus(State::Available, &manifest,
                "Update available \xe2\x80\x94 " + manifest.version,
                manifest.url.empty() ? manifest.notesUrl : manifest.url);
        }
        if (manifest.url.empty()) return true;
        if (showStaged(&manifest)) return true;
        if (!canReplaceInstall(executable)) {
            setStatus(State::ManualDownload, &manifest,
                "Update available; install location is not writable",
                manifest.notesUrl);
            return true;
        }
        setStatus(State::Downloading, &manifest, "Downloading update " + manifest.version);
        return downloadAndStagePublic(manifest, error);
    }

    bool downloadAndStagePublic(const Manifest& manifest, std::string& error) {
        // Named by digest too, so a replaced release never continues the old file.
        const auto part = updateDir() /
            (artifactName(manifest.version) + "." + manifest.sha256.substr(0, 12) + ".part");
        const json waiting = stagedUpdate();
        removeOtherDownloads({part, updateDir() / (waiting.is_object()
            ? waiting.value("artifact", std::string()) : std::string())});
        if (!download(manifest, part, error)) {
            if (error.rfind("integrity: ", 0) == 0) {
                removeQuietly(part);
                reportOnce(manifest, error.substr(std::strlen("integrity: ")));
            }
            setStatus(State::Error, &manifest, "Update download failed: " + error,
                      manifest.notesUrl);
            return false;
        }
        if (!verifyAndStage(manifest, part, error)) {
            setStatus(State::Error, &manifest, error, manifest.notesUrl);
            return false;
        }
        return true;
    }

    void loop() {
#if defined(_WIN32)
        try { removeFinishedWindowsUpdates(); } catch (const std::exception&) {}  // next launch
#endif
        auto backoff = std::chrono::duration_cast<std::chrono::seconds>(kInitialBackoff);
        showStaged();  // left by a failed install; offered even when no check may run
        while (true) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (!forceCheck && !automaticChecks())
                    wake.wait(lock, [&] { return stopping || forceCheck; });
                if (stopping) break;
                forceCheck = false;
                status.state = State::Checking;
                status.message = "Checking for updates";
            }
            // A failed check is reported and tried again later. It never ends
            // the app the user is working in.
            bool ok = false;
            try {
                ok = store.check ? checkStore() : checkOnce();
            } catch (const std::exception& e) {
                setStatus(State::Error, nullptr, std::string("Update check failed: ") + e.what());
            } catch (...) {
                setStatus(State::Error, nullptr, "Update check failed");
            }
            if (!ok) showStaged();
            const auto delay = ok
                ? std::chrono::duration_cast<std::chrono::seconds>(kCheckInterval)
                : backoff;
            backoff = ok
                ? std::chrono::duration_cast<std::chrono::seconds>(kInitialBackoff)
                : std::min(backoff * 2,
                      std::chrono::duration_cast<std::chrono::seconds>(kMaxBackoff));
            std::unique_lock<std::mutex> lock(mutex);
            wake.wait_for(lock, delay, [&] { return stopping || forceCheck; });
            if (stopping) break;
        }
        std::lock_guard<std::mutex> lock(mutex);
        running = false;
    }
};

Updater::Updater() : impl_(std::make_unique<Impl>()) {}
Updater::~Updater() { stop(); }

void Updater::configure(std::string currentVersion, std::filesystem::path dataDir,
                        std::filesystem::path executablePath) {
    stop();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->currentVersion = std::move(currentVersion);
    impl_->dataDir = std::move(dataDir);
    impl_->executablePath = std::move(executablePath);
    createDirectoriesQuietly(impl_->updateDir());
    impl_->loadReports();
    impl_->configured = true;
    impl_->stopping = false;
    impl_->status = {};
    // A verified replacement launch finalizes the transaction left by the old
    // process. Cleanup happens only after the new executable has started.
    if (isRegularFile(impl_->stagedMetadata())) {
        try {
            auto value = json::parse(std::ifstream(impl_->stagedMetadata()));
            const bool applying = value.value("state", "staged") == "applying";
            if (applying && compareVersions(impl_->currentVersion,
                                value.at("version").get<std::string>()) < 0) {
                // The old version is running again: the install did not finish. Keep the
                // download and let the user retry it, so no launch repeats a failing install.
                value["state"] = "staged";
                value["install_failed"] = true;
                std::string error;
                impl_->writeMetadataAtomic(value, error);
            } else if (applying) {
                value["state"] = "committed";
                std::string error;
                if (impl_->writeMetadataAtomic(value, error)) {
                    std::error_code ec;
                    std::filesystem::remove(impl_->updateDir() /
                        value.at("artifact").get<std::string>(), ec);
                    std::filesystem::remove(impl_->stagedMetadata(), ec);
                }
            }
        } catch (const std::exception&) {
            // applyStagedBeforeWindow owns malformed metadata rejection.
        }
    }
}

void Updater::configureStore(std::string currentVersion, std::filesystem::path dataDir,
                             std::filesystem::path executablePath, StoreApi store) {
    stop();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->currentVersion = std::move(currentVersion);
    impl_->dataDir = std::move(dataDir);
    impl_->executablePath = std::move(executablePath);
    impl_->store = std::move(store);
    impl_->configured = true;
    impl_->stopping = false;
    impl_->status = {};
}

bool Updater::hasStagedUpdate() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->configured && isRegularFile(impl_->stagedMetadata());
}

void Updater::requestRestart(std::filesystem::path document) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->restart = true;
    impl_->restartDocument = std::move(document);
}

bool Updater::restartRequested() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->restart;
}

ApplyResult Updater::applyStagedAndRestart() {
    std::filesystem::path document;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        document = impl_->restartDocument;
    }
    ApplyResult result;
    if (impl_->store.install) {
        std::string error = agent::kEgressBlocked;  // offline mode may be newer than the offer
        result = !agent::network_locked() &&
                         impl_->store.install(impl_->storeVersion, document, error)
            ? ApplyResult::Relaunching : ApplyResult::Failed;
        if (result == ApplyResult::Failed)
            std::fprintf(stderr, "[update] not installed: %s\n", error.c_str());
    } else {
        result = applyStagedBeforeWindow(document);
    }
    if (result != ApplyResult::Relaunching) relaunchApp(impl_->executablePath, document);
    return result;
}

ApplyResult Updater::applyStagedBeforeWindow(const std::filesystem::path& document) {
    Manifest manifest;
    std::filesystem::path artifact;
    json metadata;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->configured || !isRegularFile(impl_->stagedMetadata()))
            return ApplyResult::NothingStaged;
        try {
            metadata = json::parse(std::ifstream(impl_->stagedMetadata()));
            const std::string state = metadata.value("state", "staged");
            if (state == "committed") {
                std::error_code ec;
                const auto committedArtifact = impl_->updateDir() /
                    metadata.at("artifact").get<std::string>();
                std::filesystem::remove(committedArtifact, ec);
                std::filesystem::remove(impl_->stagedMetadata(), ec);
                return ApplyResult::NothingStaged;
            }
            // An applying marker means handoff already succeeded. The replacement
            // launch owns final cleanup; this process must never apply it again.
            if (state == "applying") return ApplyResult::NothingStaged;
            if (state != "staged") throw std::runtime_error("invalid staged state");
            if (metadata.value("install_failed", false) && !impl_->restart)
                return ApplyResult::NothingStaged;
            manifest.version = metadata.at("version").get<std::string>();
            manifest.platform = metadata.at("platform").get<std::string>();
            manifest.arch = metadata.at("arch").get<std::string>();
            manifest.keyId = metadata.at("key_id").get<std::string>();
            manifest.sha256 = metadata.at("sha256").get<std::string>();
            manifest.size = metadata.at("size").get<std::uint64_t>();
            manifest.signature = metadata.at("signature").get<std::string>();
            manifest.pqKeyId = metadata.value("pq_key_id", std::string());
            manifest.pqSignature = metadata.value("pq_signature", std::string());
            manifest.notesUrl = metadata.at("notes_url").get<std::string>();
            manifest.url = metadata.value("url", std::string());
            artifact = impl_->updateDir() / metadata.at("artifact").get<std::string>();
        } catch (const std::exception&) {
            removeQuietly(impl_->stagedMetadata());
            return ApplyResult::Rejected;
        }
    }
    std::string error;
    const auto current = parseVersion(impl_->currentVersion);
    const auto target = parseVersion(manifest.version);
    if (!current || !target || compareParsed(*target, *current) <= 0 ||
        manifest.platform != platformName() || manifest.arch != architectureName() ||
        !impl_->verifyFile(manifest, artifact, error, true)) {
        removeQuietly(impl_->stagedMetadata());
        return ApplyResult::Rejected;
    }
    metadata["state"] = "applying";
    if (!impl_->writeMetadataAtomic(metadata, error)) {
        impl_->setStatus(State::Error, &manifest, error, manifest.notesUrl);
        return ApplyResult::Failed;
    }
    const ApplyResult result = applyPlatformArtifact(
        artifact, impl_->executablePath, manifest.version, document, &error);
    if (result != ApplyResult::Relaunching) {
        metadata["state"] = "staged";
        metadata["install_failed"] = true;
        std::string restoreError;
        if (!impl_->writeMetadataAtomic(metadata, restoreError) && error.empty())
            error = std::move(restoreError);
    }
    if (result == ApplyResult::ManualDownload) {
        impl_->setStatus(State::ManualDownload, &manifest, error, manifest.notesUrl);
    } else if (result == ApplyResult::Failed) {
        impl_->setStatus(State::Error, &manifest, error, manifest.notesUrl);
    }
    return result;
}

void Updater::start() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->configured || impl_->running) return;
    impl_->stopping = false;
    impl_->running = true;
    impl_->worker = std::thread([this] { impl_->loop(); });
}

void Updater::stop() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
        impl_->wake.notify_all();
    }
    if (impl_->worker.joinable()) impl_->worker.join();
}

void Updater::requestCheckNow() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->running) return;
    impl_->forceCheck = true;
    impl_->wake.notify_all();
}

bool Updater::automaticChecks() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->automaticChecks();
}

void Updater::setAutomaticChecks(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->configured) return;
        std::error_code ec;
        if (enabled) std::filesystem::remove(impl_->checksOffPath(), ec);
        else std::ofstream(impl_->checksOffPath()).put('\n');
    }
    if (enabled) requestCheckNow();
}

bool Updater::automaticChecksLockedOff() {
#if defined(_WIN32)
    DWORD value = 0, size = sizeof value;
    return RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\Chudware\\Installer", L"NoUpdateCheck",
                        RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS && value != 0;
#else
    return false;
#endif
}

bool Updater::running() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->running;
}

Snapshot Updater::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->status;
}

bool Updater::downloadAndStage(const Manifest& manifest, std::string* error) {
    std::string detail;
    const bool ok = impl_->downloadAndStagePublic(manifest, detail);
    if (error) *error = detail;
    return ok;
}

bool Updater::verifyAndStageDownloaded(const Manifest& manifest,
                                       const std::filesystem::path& downloaded,
                                       std::string* error) {
    std::string detail;
    const bool ok = impl_->verifyAndStage(manifest, downloaded, detail);
    if (error) *error = detail;
    return ok;
}

void Updater::setTestSnapshot(Snapshot value) {
    stop();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->status = std::move(value);
}

Updater& globalUpdater() {
    static Updater value;
    return value;
}

}  // namespace chudware::update

namespace chudware::update::testing {

StagedTransactionState stagedTransactionState(const std::filesystem::path& metadata) {
    if (!isRegularFile(metadata)) return StagedTransactionState::Missing;
    try {
        const std::string state = nlohmann::json::parse(std::ifstream(metadata)).value("state", "staged");
        if (state == "staged") return StagedTransactionState::Staged;
        if (state == "applying") return StagedTransactionState::Applying;
        if (state == "committed") return StagedTransactionState::Committed;
    } catch (const std::exception&) {}
    return StagedTransactionState::Invalid;
}

bool transitionStagedTransaction(const std::filesystem::path& metadata,
                                 StagedTransactionState expected,
                                 StagedTransactionState desired,
                                 std::string* error) {
    if (stagedTransactionState(metadata) != expected) {
        if (error) *error = "unexpected staged transaction state";
        return false;
    }
    try {
        auto value = nlohmann::json::parse(std::ifstream(metadata));
        const char* name = desired == StagedTransactionState::Staged ? "staged" :
            desired == StagedTransactionState::Applying ? "applying" :
            desired == StagedTransactionState::Committed ? "committed" : nullptr;
        if (!name) throw std::runtime_error("invalid desired staged transaction state");
        value["state"] = name;
        const auto temporary = metadata.string() + ".tmp";
        { std::ofstream out(temporary, std::ios::binary | std::ios::trunc); out << value.dump();
          if (!out) throw std::runtime_error("could not write staged transaction"); }
        std::error_code ec;
        std::filesystem::rename(temporary, metadata, ec);
        if (ec) throw std::runtime_error(ec.message());
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

}  // namespace chudware::update::testing
