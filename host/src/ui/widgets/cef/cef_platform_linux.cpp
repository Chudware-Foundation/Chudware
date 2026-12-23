// cef/cef_platform_linux.cpp — Linux half of the CEF platform seam.
// Compiled only with CHUDWARE_ENABLE_CEF (design: docs/design/cef_webview.md).
#include "cef_platform.h"

#include <fcntl.h>
#include <linux/capability.h>
#include <sched.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "util/platform_paths.h"

namespace ui::cef_platform {

CefMainArgs main_args(int argc, char** argv) {
    return CefMainArgs(argc, argv);
}

std::string executable_dir() {
    const std::string p = chudware::platform::executablePath();
    const auto slash = p.find_last_of('/');
    return slash == std::string::npos ? std::string(".") : p.substr(0, slash);
}

std::string helper_path() {
    return executable_dir() + "/chudware_cef_helper";
}

void set_sandbox_info(void*) {}
void* sandbox_info() { return nullptr; }
void prepare_child(CefRefPtr<CefCommandLine>) {}

namespace {
bool g_daemon_process = false;
}  // namespace

void set_daemon_process(bool daemon) { g_daemon_process = daemon; }

std::string cache_root() {
    // CHUDWARE_CEF_CACHE_ROOT lets a --cef-shot diagnostic run alongside the live
    // app: the process singleton is keyed on root_cache_path, so a distinct dir
    // dodges "CefInitialize FAILED / Opening in existing browser session".
    if (const char* ov = std::getenv("CHUDWARE_CEF_CACHE_ROOT"); ov && ov[0])
        return std::string(ov);
    // GUI vs daemon: separate ProcessSingleton roots (see cef_platform.h).
    const char* leaf = g_daemon_process ? "cef_cache_daemon" : "cef_cache_gui";
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0])
        return std::string(xdg) + "/chudware/" + leaf;
    if (const char* home = std::getenv("HOME"); home && home[0])
        return std::string(home) + "/.local/share/chudware/" + leaf;
    return executable_dir() + "/" + leaf;   // last-resort fallback
}

namespace {

bool write_file(const char* path, const char* text) {
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const auto size = static_cast<ssize_t>(std::strlen(text));
    const bool ok = ::write(fd, text, size) == size;
    ::close(fd);
    return ok;
}

// May this user make user namespaces and use them? The same steps as Chromium's
// Credentials::CanCreateProcessInNewUserNS, because a system can allow the first and
// refuse the rest (AppArmor on Ubuntu). Runs before CEF starts any thread.
bool user_namespaces_work() {
    char uid_map[64], gid_map[64];
    std::snprintf(uid_map, sizeof uid_map, "%u %u 1\n", ::getuid(), ::getuid());
    std::snprintf(gid_map, sizeof gid_map, "%u %u 1\n", ::getgid(), ::getgid());
    const auto child = static_cast<pid_t>(
        ::syscall(SYS_clone, CLONE_NEWUSER | SIGCHLD, nullptr, nullptr, nullptr, nullptr));
    if (child == 0) {
        // Only system calls here: this is a fork of a process that may have threads.
        __user_cap_header_struct header{_LINUX_CAPABILITY_VERSION_3, 0};
        __user_cap_data_struct none[2]{};
        const bool ok = write_file("/proc/self/setgroups", "deny") &&
                        write_file("/proc/self/gid_map", gid_map) &&
                        write_file("/proc/self/uid_map", uid_map) &&
                        ::syscall(SYS_capset, &header, none) == 0 &&
                        ::syscall(SYS_unshare, CLONE_NEWUSER) == 0;
        ::_exit(ok ? 0 : 1);
    }
    if (child < 0) return false;
    int status = 0;
    while (::waitpid(child, &status, 0) < 0)
        if (errno != EINTR) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

// Chromium's setuid helper, for systems without user namespaces. The packages install it
// owned by root with mode 4755; an AppImage or a source build cannot.
bool setuid_sandbox_installed() {
    const std::string helper = executable_dir() + "/chrome-sandbox";
    struct stat st{};
    struct statvfs fs{};
    return ::stat(helper.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0 &&
           (st.st_mode & S_ISUID) && (st.st_mode & S_IXOTH) &&
           ::statvfs(helper.c_str(), &fs) == 0 && !(fs.f_flag & ST_NOSUID);
}

}  // namespace

void configure_settings(CefSettings& settings) {
    // Chromium ends the whole process when its sandbox cannot start, so ask first.
    if (::getuid() != 0 && (user_namespaces_work() || setuid_sandbox_installed())) return;
    settings.no_sandbox = 1;
    std::fprintf(stderr, "[cef] this system does not let Chromium start its sandbox "
                         "(no user namespaces, or running as root); see "
                         "docs/design/cef_webview.md\n");
}

}  // namespace ui::cef_platform
