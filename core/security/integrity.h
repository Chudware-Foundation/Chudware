#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace chudware::security {

// Startup hashes every executable/library/worker/policy row plus 1-in-16 resources;
// ProtectedOperation narrows to the caller's own executable; Full hashes everything.
// ManifestOnly authenticates the signed manifest and hashes NO payload file — it is
// for callers that then verify exactly one named row themselves (see
// verifyInstalledManifestEntry). Re-using Startup there re-hashed the entire ~800 MB
// payload per single-file check, which is what made cold start take ~20 s.
enum class VerifyMode { Startup, ProtectedOperation, Full, ManifestOnly };

enum class IntegrityReason {
    Ok,
    DeveloperBuild,
    RootNotFound,
    ManifestMissing,
    SignatureMissing,
    IoError,
    InvalidJson,
    NonCanonicalManifest,
    InvalidSchema,
    UnknownKey,
    InvalidSignature,
    UnsafePath,
    MissingFile,
    NotRegularFile,
    SymlinkRejected,
    SizeMismatch,
    HashMismatch,
    ModeMismatch,
};

struct FileVerdict {
    bool ok = false;
    IntegrityReason reason = IntegrityReason::IoError;
    std::string path;
    std::string detail;
};

struct IntegrityResult {
    bool ok = false;
    IntegrityReason reason = IntegrityReason::IoError;
    std::filesystem::path root;
    std::string detail;
    std::vector<FileVerdict> files;
};

inline constexpr int kIntegrityFailureExitCode = 78;

// How much of a payload file is read at once. Up to 64 files are open at a time, so on a hard
// disk every read is a seek: 64 KiB pieces took twice as long there or more. An SSD and
// cached files are as fast with either.
inline constexpr std::size_t kPayloadPieceBytes = 512u << 10;

std::filesystem::path installedPayloadRoot(const std::filesystem::path& executable);

FileVerdict verifyManifestEntry(const std::filesystem::path& root,
                                std::string_view relativePath,
                                std::uintmax_t expectedSize,
                                std::string_view expectedSha256,
                                std::uint32_t expectedMode = 0);

// Verifies exactly one named manifest row after authenticating the canonical manifest.
// Fails closed when the path is absent, duplicated, or has a different kind.
FileVerdict verifyInstalledManifestEntry(const std::filesystem::path& executable,
                                         std::string_view relativePath,
                                         std::string_view expectedKind);

#if defined(_WIN32)
FileVerdict verifyInstalledManifestHandle(const std::filesystem::path& executable,
                                          std::string_view relativePath,
                                          std::string_view expectedKind,
                                          void* fileHandle);
// verifyInstalledManifestHandle, done once per process for a file that stays put. The first
// Ok verdict keeps a read handle on the file, shared for read and delete but never write,
// until the process exits. A later call whose handle names that same NTFS file returns Ok
// without re-authenticating the manifest or re-reading the file; anything else, a renamed-away
// or replaced file included, gets the full check.
FileVerdict verifyInstalledManifestHandleOnce(const std::filesystem::path& executable,
                                              std::string_view relativePath,
                                              std::string_view expectedKind,
                                              void* fileHandle);
#else
FileVerdict verifyInstalledManifestFd(const std::filesystem::path& executable,
                                      std::string_view relativePath,
                                      std::string_view expectedKind,
                                      int fd);
#endif

IntegrityResult verifyPayloadManifest(const std::filesystem::path& root,
                                      const std::filesystem::path& manifest,
                                      const std::filesystem::path& signature,
                                      VerifyMode mode = VerifyMode::Full,
                                      const std::filesystem::path& executable = {});

// Verifies the exact caller-held manifest/signature bytes. Callers that pin file handles
// use this overload so the authenticated bytes are the same bytes they subsequently parse.
IntegrityResult verifyPayloadManifestBytes(const std::filesystem::path& root,
                                           std::string_view manifestBytes,
                                           std::string_view signatureBytes,
                                           VerifyMode mode = VerifyMode::Full,
                                           const std::filesystem::path& executable = {});

IntegrityResult verifyInstalledPayload(const std::filesystem::path& executable,
                                       VerifyMode mode);

#if defined(_WIN32)
// Startup verification for a long-lived process (hostd) that also pins what it verified:
// each hashed non-resource row on an NTFS volume stays open, write sharing denied, until
// the process exits. Later ProtectedOperation checks in this process skip the hash of a
// row whose path still names its pinned file and whose signed manifest row is unchanged;
// everything else is hashed as before. A failed verification pins nothing.
// `rootFilesVerified` is called once, from the calling thread, as soon as every program and
// library directly in the payload root (libcef.dll aside, which hostd never loads) has passed
// and is held against writing, while the rest is still to be hashed. hostd loads the engine
// from there. It is not called when one of them failed.
IntegrityResult verifyPayloadManifestPinned(const std::filesystem::path& root,
                                            const std::filesystem::path& manifest,
                                            const std::filesystem::path& signature,
                                            const std::filesystem::path& executable,
                                            const std::function<void()>& rootFilesVerified = {});
IntegrityResult verifyInstalledPayloadPinned(const std::filesystem::path& executable,
                                             const std::function<void()>& rootFilesVerified = {});
#endif

const char* integrityReasonName(IntegrityReason reason) noexcept;

// Test seam: lowercase-hex SHA-256 of `bytes`, fed in irregular pieces. `portable`
// forces the built-in software compressor; otherwise this is the hasher payload files
// go through (Windows: CNG, and "" if CNG is unavailable or fails, so a test can tell
// it did not silently fall back). Off Windows both choices are the built-in one.
std::string payloadSha256Hex(std::string_view bytes, bool portable);

}  // namespace chudware::security
