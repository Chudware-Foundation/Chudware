#include "updater.h"

#if defined(__linux__)

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace chudware::update {
namespace {


bool copyDurable(const std::filesystem::path& source,
                 const std::filesystem::path& destination,
                 std::string* error) {
    const int in = ::open(source.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        if (error) *error = "cannot open staged AppImage: " + std::string(std::strerror(errno));
        return false;
    }
    const int out = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    if (out < 0) {
        if (error) *error = "install location is not writable: " + std::string(std::strerror(errno));
        ::close(in);
        return false;
    }
    char buffer[1024 * 1024];
    bool ok = true;
    while (true) {
        const ssize_t count = ::read(in, buffer, sizeof(buffer));
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            if (error) *error = "reading staged AppImage failed: " + std::string(std::strerror(errno));
            ok = false;
            break;
        }
        ssize_t written = 0;
        while (written < count) {
            const ssize_t n = ::write(out, buffer + written, static_cast<std::size_t>(count - written));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                if (error) *error = "writing AppImage beside installation failed: " +
                                    std::string(std::strerror(errno));
                ok = false;
                break;
            }
            written += n;
        }
        if (!ok) break;
    }
    if (ok && ::fchmod(out, 0755) != 0) {
        if (error) *error = "chmod +x failed: " + std::string(std::strerror(errno));
        ok = false;
    }
    if (ok && ::fsync(out) != 0) {
        if (error) *error = "fsync of replacement AppImage failed: " + std::string(std::strerror(errno));
        ok = false;
    }
    ::close(out);
    ::close(in);
    if (!ok) std::filesystem::remove(destination);
    return ok;
}

std::filesystem::path installedApp(const std::filesystem::path& executablePath) {
    const char* appImage = std::getenv("APPIMAGE");
    return appImage && *appImage ? std::filesystem::path(appImage) : executablePath;
}

}  // namespace

void relaunchApp(const std::filesystem::path& executablePath,
                 const std::filesystem::path& document) {
    const std::filesystem::path installed = installedApp(executablePath);
    char* const argv[] = {const_cast<char*>(installed.c_str()),
                          document.empty() ? nullptr : const_cast<char*>(document.c_str()),
                          nullptr};
    ::execv(installed.c_str(), argv);
}

ApplyResult applyPlatformArtifact(const std::filesystem::path& verifiedArtifact,
                                  const std::filesystem::path& executablePath,
                                  const std::string&,
                                  const std::filesystem::path& document,
                                  std::string* error) {
    const std::filesystem::path installed = installedApp(executablePath);
    if (installed.empty()) {
        if (error) *error = "cannot determine the installed AppImage path";
        return ApplyResult::ManualDownload;
    }
    const std::filesystem::path replacement = installed.string() + ".update";
    if (!copyDurable(verifiedArtifact, replacement, error))
        return ApplyResult::ManualDownload;
    if (::rename(replacement.c_str(), installed.c_str()) != 0) {
        const int renameError = errno;
        if (error) *error = "atomic AppImage replacement failed: " +
                            std::string(std::strerror(renameError));
        std::filesystem::remove(replacement);
        return renameError == EACCES || renameError == EPERM || renameError == EROFS
            ? ApplyResult::ManualDownload : ApplyResult::Failed;
    }
    const int directory = ::open(installed.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory >= 0) {
        (void)::fsync(directory);
        ::close(directory);
    }
    relaunchApp(executablePath, document);
    if (error) *error = "updated AppImage installed but relaunch failed: " +
                        std::string(std::strerror(errno));
    return ApplyResult::Failed;
}

}  // namespace chudware::update

#endif
