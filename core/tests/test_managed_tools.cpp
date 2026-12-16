// The helper programs' folders on PATH and the user's setup choice (util/managed_tools.h).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "util/managed_tools.h"
#include "util/platform_paths.h"

namespace fs = std::filesystem;
namespace platform = chudware::platform;

namespace {

struct TempDir {
    fs::path path = fs::temp_directory_path() /
                    fs::u8path("chudware-tools-\xc3\xbc-" + std::to_string(std::random_device{}()));
    TempDir() { fs::create_directories(path); }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

void write(const fs::path& file, const std::string& text = "") {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

void setVariable(const char* name, const fs::path& value) {
#ifdef _WIN32
    ::_wputenv_s(fs::path(name).c_str(), value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

constexpr const char* kPlatform =
#if defined(_WIN32)
    "windows-x86_64";
#elif defined(__APPLE__)
    "macos";
#else
    "linux-x86_64";
#endif

}  // namespace

TEST_CASE("the user's newest installed copy goes before ours") {
    TempDir temp;
    setVariable("CHUDWARE_TEST_PROGRAMS", temp.path);
    write(temp.path / "KiCad/9.0/bin/kicad-cli.exe");
    write(temp.path / "KiCad/10.0/bin/kicad-cli.exe");
    fs::create_directories(temp.path / "KiCad/11.0/bin");  // left behind by an uninstall
    const std::string pattern = "%CHUDWARE_TEST_PROGRAMS%/KiCad/*/bin/kicad-cli.exe";
    CHECK(platform::installedCopyDir({pattern}) == temp.path / "KiCad/10.0/bin");
    CHECK(platform::installedCopyDir({"%CHUDWARE_TEST_UNSET%/KiCad/*/bin/kicad-cli.exe"}).empty());
    CHECK(platform::installedCopyDir({"%CHUDWARE_TEST_PROGRAMS%/KiCad/9.0/bin/kicad-cli.exe"}) ==
          temp.path / "KiCad/9.0/bin");

    const fs::path lock = temp.path / "tools.lock.json", root = temp.path / "tools";
    write(lock, std::string(R"({"tools": [{"name": "kicad", "platform": ")") + kPlatform +
                    R"(", "bin": ["bin"], "installed_at": [")" + pattern + R"("]},
                    {"name": "ninja", "platform": ")" + kPlatform + R"(", "bin": ["."]},
                    {"name": "other", "platform": "somewhere-else", "bin": ["bin"]}]})");
    const auto dirs = platform::managedToolDirs(lock, root);
    REQUIRE(dirs.size() == 3);
    CHECK(dirs[0] == temp.path / "KiCad/10.0/bin");
    CHECK(dirs[1] == root / "kicad" / "bin");
    CHECK(dirs[2] == root / "ninja");
    CHECK(platform::managedToolDirs(temp.path / "missing.json", root).empty());
}

TEST_CASE("the Store version waits for the user's answer, the others do not") {
    using platform::SetupChoice;
    TempDir temp;
    const fs::path root = temp.path / "tools";
    CHECK(platform::setupChoice(root, false) == SetupChoice::Running);
    CHECK(platform::setupChoice(root, true) == SetupChoice::NotAsked);
    REQUIRE(platform::chooseSetup(root, true, false));
    CHECK(platform::setupChoice(root, true) == SetupChoice::Declined);
    REQUIRE(platform::chooseSetup(root, true, true));
    CHECK(platform::setupChoice(root, true) == SetupChoice::Running);
    REQUIRE(platform::chooseSetup(root, true, false));
    CHECK(platform::setupChoice(root, true) == SetupChoice::Paused);
    write(temp.path / "file");
    CHECK_FALSE(platform::chooseSetup(temp.path / "file", true, true));
}

TEST_CASE("a bad override is named") {
    setVariable("CHUDWARE_TEST_TOOL", "/nowhere/tool");
    const std::string message = platform::toolNotReady("Tool", "Install it.", "CHUDWARE_TEST_TOOL");
    CHECK(message.find("CHUDWARE_TEST_TOOL") != std::string::npos);
    CHECK(message.find("/nowhere/tool") != std::string::npos);
    CHECK(platform::toolNotReady("Tool", "Install it.", "CHUDWARE_TEST_UNSET") ==
          platform::toolNotReady("Tool", "Install it."));
}
