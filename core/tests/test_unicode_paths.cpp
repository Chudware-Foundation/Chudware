// Files and user folders whose names are not ASCII, through code that takes paths as plain
// strings. On Windows this depends on the program's manifest (cmake/ChudwareUtf8Manifest.cmake):
// without it those strings use the ANSI code page, which is not UTF-8 and cannot hold most names.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include <nlohmann/json.hpp>

#include "agent/paths.h"
#include "geom/aicm.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "../../services/ipc/ipc_discovery.h"
#endif

namespace fs = std::filesystem;

namespace {

// The process environment, set the way the OS hands it over: wide on Windows.
struct AppData {
#ifdef _WIN32
    std::wstring old;
    explicit AppData(const fs::path& value) {
        if (const wchar_t* v = ::_wgetenv(L"APPDATA")) old = v;
        ::_wputenv_s(L"APPDATA", value.c_str());
    }
    ~AppData() { ::_wputenv_s(L"APPDATA", old.c_str()); }
#else
    std::string old;
    explicit AppData(const fs::path& value) {
        if (const char* v = std::getenv("XDG_DATA_HOME")) old = v;
        ::setenv("XDG_DATA_HOME", value.c_str(), 1);
    }
    ~AppData() {
        if (old.empty()) ::unsetenv("XDG_DATA_HOME");
        else ::setenv("XDG_DATA_HOME", old.c_str(), 1);
    }
#endif
};

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& name)
        : path(fs::temp_directory_path() /
               ("chudware-unicode-paths-" + std::to_string(std::random_device{}())) /
               fs::u8path(name)) {
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path.parent_path(), ec); }
};

}  // namespace

TEST_CASE("paths outside ASCII reach the file they name") {
    // In code page 1252, partly in it, in other code pages, and outside the BMP.
    for (const std::string name : {"J\xc3\xbcrgen",                             // Jürgen
                                   "\xc5\x81ukasz \xd0\x98\xd0\xb2\xd0\xb0\xd0\xbd",  // Łukasz Иван
                                   "\xe5\xb1\xb1\xe7\x94\xb0",                  // 山田
                                   "\xf0\x9f\x94\xa9"}) {                       // nut and bolt
        CAPTURE(name);
        TempDir temp(name);
        const std::string dir = temp.path.u8string();

        // fopen on a UTF-8 string.
        const fs::path mesh = temp.path / fs::u8path(name + ".aicm");
        CHECK(aicm::write_aicm_file(mesh.u8string(), {}));
        CHECK(fs::exists(mesh));

        // A std::string handed to a stream and to fs::path.
        const fs::path text = temp.path / "note.txt";
        std::ofstream(text.u8string()) << "x";
        CHECK(fs::exists(text));
        CHECK(fs::path(dir) == temp.path);

        // path.string() in an RPC reply: dump() throws on a byte that is not UTF-8.
        std::string shown;
        CHECK_NOTHROW(shown = temp.path.string());
        CHECK(shown == dir);
        CHECK_NOTHROW(nlohmann::json(shown).dump());

        // A user folder from the environment.
        AppData appdata(temp.path);
        CHECK(chudware::agent::appdata_root() == temp.path / "Chudware");
#ifdef _WIN32
        // hostd keeps its lock, pid file and log here and cannot start without it.
        CHECK(chudware_ipc::stateDir() == (temp.path / "Chudware").u8string());
        CHECK(fs::is_directory(temp.path / "Chudware"));
#endif
    }
}

#ifdef _WIN32
TEST_CASE("the process code page is UTF-8") { CHECK(::GetACP() == CP_UTF8); }
#endif
