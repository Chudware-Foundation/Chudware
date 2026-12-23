// Network lockdown (agent/egress.cpp). Runs against a scratch config folder; the machine
// policy itself is not written here, so the cases that need it off are skipped where it is on.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "agent/egress.h"
#include "agent/http.h"
#include "agent/paths.h"

using namespace chudware::agent;
namespace fs = std::filesystem;

namespace {
void set_env(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

// Writes config.json and waits out the two-second recheck.
bool locked_with(const std::string& config) {
    fs::create_directories(paths_config().parent_path());
    std::ofstream(paths_config(), std::ios::binary | std::ios::trunc) << config;
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));
    return network_locked();
}
}  // namespace

TEST_CASE("network lockdown follows the user's setting and stops native requests") {
    const fs::path scratch = fs::temp_directory_path() / "chudware_egress_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    set_env("APPDATA", scratch.string());
    set_env("XDG_DATA_HOME", scratch.string());

    // Half written before any good read: closed, never "offline is off".
    CHECK(locked_with(R"({"offline_mode": fal)"));

    if (!machine_network_locked()) {
        CHECK_FALSE(locked_with("{}"));
        CHECK(egress_allowed("https://example.com/x"));
        // Half written after a good read: the last answer stands.
        CHECK_FALSE(locked_with(R"({"offline_mode": tr)"));
        CHECK_FALSE(locked_with(R"({"compliance_mode": "redact"})"));
    }
    CHECK(locked_with(R"({"compliance_mode": "Local-Only"})"));
    CHECK(locked_with(R"({"copilot": {"location": "this_computer_only"}})"));
    CHECK(locked_with(R"({"offline_mode": true})"));

    for (const char* url : {"https://example.com/x", "http://10.0.0.5/", "https://127.0.0.1.example.com/",
                            "https://localhost@example.com/", "http://[2001:db8::1]:80/",
                            "https://example.com\\@localhost/"})
        CHECK_MESSAGE(!egress_allowed(url), url);
    for (const char* url : {"http://127.0.0.1:1234/v1", "http://localhost:8080", "http://[::1]:80/x"})
        CHECK_MESSAGE(egress_allowed(url), url);

    const HttpResponse got = http_get("https://example.com/", {}, 5000);
    CHECK(got.status == 0);
    CHECK(got.error == kEgressBlocked);
    CHECK(http_post("https://example.com/", {}, "{}", 5000).error == kEgressBlocked);
    CHECK(http_post_stream("https://example.com/", {}, "{}", nullptr, 5000).error == kEgressBlocked);

    lock_down_child_environment();
    CHECK(std::string(std::getenv("HTTPS_PROXY")) == "http://127.0.0.1:9");
    CHECK(std::string(std::getenv("GIT_ALLOW_PROTOCOL")) == "file");
    fs::remove_all(scratch);
}
