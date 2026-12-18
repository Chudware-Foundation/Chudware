// core::LatestFileWrite: the window layout is written on another thread, the newest text
// wins, and flush() leaves it in the file. GL-free.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "core/latest_file_write.h"

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

int g_failures = 0;

void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

std::string contents(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

int main() {
    std::error_code ec;
    // A profile folder with a non-ASCII name, as a Windows user name can be.
    const fs::path dir = fs::temp_directory_path() /
                         fs::u8path("chudware_latest_file_write_\xc3\xa9\xe6\x97\xa5");
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path file = dir / "layout.ini";

    {
        core::LatestFileWrite writer(file);
        writer.flush();
        check(!fs::exists(file), "nothing is written before the first save");

        // 2000 saves of 64 KB: were each one written before save() returned, this would be
        // 128 MB of file writes.
        const std::string padding(64 * 1024, 'x');
        const auto start = Clock::now();
        for (int i = 0; i < 2000; ++i) writer.save(std::to_string(i) + "\n" + padding);
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        std::printf("2000 saves of 64 KB returned in %.1f ms\n", ms);
        writer.flush();
        check(contents(file) == "1999\n" + padding, "flush() leaves the newest text in the file");

        writer.save("short");
        writer.flush();
        check(contents(file) == "short", "a shorter text replaces the file, not its beginning");
        writer.flush();
        check(contents(file) == "short", "a second flush() changes nothing");

        // The same text again is not written: the file, removed here, must stay away.
        fs::remove(file, ec);
        writer.save("short");
        writer.flush();
        check(!fs::exists(file), "saving unchanged text writes nothing");
        writer.save("changed");
        writer.flush();
        check(contents(file) == "changed", "changed text is written again");

        writer.save("at exit");
    }
    check(contents(file) == "at exit", "text saved just before destruction is written");

    fs::remove_all(dir, ec);
    std::printf("%s\n", g_failures ? "test_latest_file_write FAILED" : "test_latest_file_write ok");
    return g_failures ? 1 : 0;
}
