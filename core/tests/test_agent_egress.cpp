// Network lockdown (agent/egress.cpp), against a stand-in policy: a scratch registry key on Windows,
// CHUDWARE_POLICY_FILE elsewhere (set for this test in core/CMakeLists.txt).
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

#include "agent/egress.h"
#include "agent/http.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace chudware::agent;

namespace {
#ifdef _WIN32
const wchar_t* const kScratch = L"Software\\ChudwareTest\\Egress";

struct Policy {
    HKEY root = nullptr;
    Policy() {
        REQUIRE(RegCreateKeyExW(HKEY_CURRENT_USER, kScratch, 0, nullptr, 0, KEY_ALL_ACCESS, nullptr,
                                &root, nullptr) == ERROR_SUCCESS);
        // For this process only: its HKEY_LOCAL_MACHINE is the scratch key.
        REQUIRE(RegOverridePredefKey(HKEY_LOCAL_MACHINE, root) == ERROR_SUCCESS);
    }
    ~Policy() {
        RegOverridePredefKey(HKEY_LOCAL_MACHINE, nullptr);
        RegCloseKey(root);
        RegDeleteTreeW(HKEY_CURRENT_USER, kScratch);
    }
    void set(bool on) {
        HKEY key = nullptr;
        REQUIRE(RegCreateKeyExW(root, L"Software\\Policies\\Chudware", 0, nullptr, 0,
                                KEY_WRITE | KEY_WOW64_64KEY, nullptr, &key, nullptr) == ERROR_SUCCESS);
        const DWORD value = on ? 1 : 0;
        RegSetValueExW(key, L"NetworkLockdown", 0, REG_DWORD,
                       reinterpret_cast<const BYTE*>(&value), sizeof value);
        RegCloseKey(key);
    }
};
#else
struct Policy {
    ~Policy() { std::remove(CHUDWARE_POLICY_FILE); }
    void write(const char* text) { std::ofstream(CHUDWARE_POLICY_FILE, std::ios::trunc) << text; }
    void set(bool on) { write(on ? R"({"network_lockdown": true})" : R"({"network_lockdown": false})"); }
};
#endif
}  // namespace

TEST_CASE("network lockdown follows the administrator's policy and stops native requests") {
    Policy policy;
    CHECK_FALSE(machine_network_locked());  // no policy at all
    policy.set(false);
    CHECK_FALSE(network_locked());
    CHECK(egress_allowed("https://example.com/x"));
#ifndef _WIN32
    policy.write("{\"network_lockdown\": tr");
    CHECK(machine_network_locked());  // there but unreadable: closed
#endif
    policy.set(true);
    CHECK(machine_network_locked());
    std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // the recheck interval
    CHECK(network_locked());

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
}
