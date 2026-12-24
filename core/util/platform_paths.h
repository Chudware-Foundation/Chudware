#pragma once
// Process-identity primitives, one spelling per OS.
//
// Six hand-rolled copies of readlink("/proc/self/exe") used to live across
// core/, host/ and services/. Every one of them silently returned nothing on
// Darwin (there is no /proc there) and three of them re-implemented the same
// UTF-16 -> UTF-8 conversion on Windows. Route every call site through here.
//
// Nothing here throws or logs; every function reports
// failure by value ("" / false / empty path).

#include <filesystem>
#include <string>
#include <system_error>

namespace chudware::platform {

// Absolute path of the running executable, or "" when it cannot be determined.
//   Linux    readlink("/proc/self/exe")
//   Darwin   _NSGetExecutablePath() + realpath() (the raw value may be relative
//            and may contain symlinks/"..", which /proc/self/exe never is)
//   Windows  GetModuleFileNameW() transcoded to UTF-8
//   Wasm     always "" — a browser tab has no executable image
std::string executablePath();

// Linux: the file mapped at `symbol`, i.e. the module that holds it; "" elsewhere or when
// unknown. The packaged engine is loaded through /proc/self/fd/N and N is closed after
// dlopen, so dladdr keeps that stale spelling while the mapping names the real library.
// Pass the address of a symbol with internal linkage in the calling file.
std::string mappedModulePath(const void* symbol);

// True when Windows started this process from an installed MSIX package (the Microsoft Store
// build). Windows then owns updates, the install folder is read-only and versioned, and other
// programs cannot run anything inside it. Always false on other systems.
bool packagedApp();

// Environment variable `name` (ASCII) as UTF-8, or "" when unset. On Windows std::getenv
// answers in the ANSI code page, which loses a user name outside it; build paths from this
// with std::filesystem::u8path.
std::string environmentUtf8(const char* name);

// Linux: makes the temporary folder of this process, and of everything it starts, one that only
// the user can open: <temp>/chudware-<uid>. The system's own one is shared by all users of the
// computer. Not in the runtime folder, which is in memory and too small for a mesh. A folder that
// is private already stays. The system does not delete the folder while the process runs. Does
// nothing on Windows and macOS, where the folder always is private. Call before any thread
// starts. Mirrored by use_private_temp_folder() in services/paths.py.
void usePrivateTempFolder();

// True while `pid` names a live, non-zombie process. pid <= 1 is always false:
// no caller means init, and every caller here is asking about a peer it spawned
// or recorded. A pid owned by another user counts as alive (kill(2) reports
// EPERM, which proves existence) so a recycled pid is never mistaken for a free
// slot. Zombies are excluded — that is what the /proc/<pid>/stat state check
// bought on Linux and what sysctl(KERN_PROC_PID) buys on Darwin.
bool processAlive(long pid);

// Developer-build source checkout: the nearest ancestor of the executable's
// directory, then of the current directory, that contains
// services/worker_main.py. Empty when neither lies inside a checkout (always
// empty in the browser).
std::filesystem::path developerSourceRoot();

// rename(from, to) over an existing file. A plain Windows rename is refused while any
// process has `to` open, or holds the folder without sharing write. Between two names in
// one folder, both are worked around; only an open that does not share delete still blocks,
// and that is retried for a few seconds. The old file stays in place on failure.
bool replaceFile(const std::filesystem::path& from, const std::filesystem::path& to,
                 std::error_code& ec);

// `p` with each existing folder and file named the way the disk spells it, and the drive
// letter upper case. Windows opens "..\Parts\BLOCK.step+" for parts\block.step+, so a
// path the user typed can differ from the disk in letter case; written into a document
// unchanged, it names nothing on a case-sensitive Linux or macOS disk. The first missing
// part and everything after it keep their spelling. Other OSes: `p` unchanged.
std::filesystem::path onDiskSpelling(const std::filesystem::path& p);

}  // namespace chudware::platform
