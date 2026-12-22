// test_runtime_data.cpp — where the GUI finds the data files a package ships, in the folder
// layouts of the installed Windows and Linux app and of a source checkout.

#include "core/runtime_data.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;

static fs::path g_exeDir, g_appDir;
std::string exeDir() { return g_exeDir.string(); }
std::string appDir() { return g_appDir.string(); }

static int g_failures = 0;
#define CHECK(cond, what)                                                                          \
    do {                                                                                           \
        const bool ok = (cond);                                                                    \
        std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what);                                       \
        if (!ok) ++g_failures;                                                                     \
    } while (0)

static const char* const kFile = "services/sim/materials.json";

static void put(const fs::path& app, const std::string& text) {
    fs::create_directories((app / kFile).parent_path());
    std::ofstream(app / kFile) << text;
}

static std::string found() {
    std::ifstream file(runtimeDataFile(kFile));
    return {std::istreambuf_iterator<char>(file), {}};
}

int main() {
    const fs::path root = fs::temp_directory_path() /
        ("chudware_runtime_data_" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    // New installs have no per-user app folder, which is what appDir() falls back to.
    g_appDir = root / "data" / "Chudware" / "app";

    g_exeDir = root / "windows";
    put(g_exeDir / "sidecars" / "python" / "app", "windows");
    CHECK(found() == "windows", "an installed Windows app reads the packaged file");

    g_exeDir = root / "linux" / "usr" / "bin";
    fs::create_directories(g_exeDir);
    put(root / "linux" / "usr" / "lib" / "chudware-python" / "app", "linux");
    CHECK(found() == "linux", "an installed Linux app reads the packaged file");

    put(g_appDir, "old release");
    CHECK(found() == "linux", "a per-user copy of an old release does not hide the packaged file");

    g_exeDir = root / "checkout" / "host" / "build" / "bin";
    fs::create_directories(g_exeDir);
    g_appDir = root / "checkout";
    put(g_appDir, "checkout");
    CHECK(found() == "checkout", "a source build reads the checkout");

    std::error_code ec;
    fs::remove_all(root, ec);
    return g_failures ? 1 : 0;
}
