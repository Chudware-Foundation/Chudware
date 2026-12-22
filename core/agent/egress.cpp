// core/agent/egress.cpp — see egress.h.
#include "agent/egress.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>

#include <nlohmann/json.hpp>

#include "agent/paths.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace chudware {
namespace agent {

namespace {

using json = nlohmann::json;

std::string lowered(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// nullopt: the file is missing. A discarded value: it is there and cannot be read or parsed.
std::optional<json> read_json(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !ec) return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in) return json(json::value_t::discarded);
    return json::parse(in, nullptr, /*allow_exceptions=*/false);
}

bool config_locked(const json& cfg) {
    if (!cfg.is_object()) return false;
    if (const auto it = cfg.find("offline_mode");
        it != cfg.end() && ((it->is_boolean() && it->get<bool>()) ||
                            (it->is_number() && it->get<double>() != 0.0)))
        return true;
    if (const auto it = cfg.find("compliance_mode"); it != cfg.end() && it->is_string()) {
        std::string mode = lowered(it->get<std::string>());
        mode.erase(std::remove_if(mode.begin(), mode.end(),
                                  [](unsigned char c) { return std::isspace(c) != 0; }),
                   mode.end());
        std::replace(mode.begin(), mode.end(), '-', '_');
        if (mode == "local_only" || mode == "localonly" || mode == "local") return true;
    }
    const auto copilot = cfg.find("copilot");
    if (copilot == cfg.end() || !copilot->is_object()) return false;
    const auto location = copilot->find("location");
    return location != copilot->end() && location->is_string() &&
           location->get<std::string>() == "this_computer_only";
}

}  // namespace

const char* const kEgressBlocked =
    "network lockdown is on; only this computer may be contacted";

bool machine_network_locked() {
#ifdef _WIN32
    DWORD value = 0, size = sizeof value;
    const LSTATUS status =
        RegGetValueW(HKEY_LOCAL_MACHINE, L"Software\\Policies\\Chudware", L"NetworkLockdown",
                     RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &value, &size);
    if (status == ERROR_FILE_NOT_FOUND) return false;
    return status != ERROR_SUCCESS || value != 0;
#else
    const auto policy = read_json("/etc/chudware/policy.json");
    if (!policy) return false;
    if (!policy->is_object()) return true;
    const auto it = policy->find("network_lockdown");
    return it != policy->end() && !(it->is_boolean() && !it->get<bool>());
#endif
}

bool network_locked() {
    using Clock = std::chrono::steady_clock;
    static std::mutex mutex;
    static std::optional<Clock::time_point> checked;
    static std::optional<bool> user;
    static bool locked = false;

    std::lock_guard<std::mutex> lock(mutex);
    const auto now = Clock::now();
    if (checked && now - *checked < std::chrono::seconds(2)) return locked;
    checked = now;
    const auto cfg = read_json(paths_config());
    // Another process may be writing config.json. Never read that as "offline is off".
    if (!cfg) user = false;
    else if (!cfg->is_discarded()) user = config_locked(*cfg);
    else if (!user) user = true;
    locked = machine_network_locked() || *user;
    return locked;
}

bool egress_allowed(const std::string& url) {
    const auto scheme = url.find("://");
    std::string host = scheme == std::string::npos ? url : url.substr(scheme + 3);
    host = host.substr(0, host.find_first_of("/?#\\"));
    if (const auto at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    if (!host.empty() && host.front() == '[') host = host.substr(1, host.find(']') - 1);
    else host = host.substr(0, host.find(':'));
    host = lowered(host);
    // 127.x.y.z only as a full dotted address: "127.0.0.1.example.com" is a remote name.
    const bool v4 = host.rfind("127.", 0) == 0 &&
                    host.find_first_not_of("0123456789.") == std::string::npos;
    if (v4 || host == "localhost" || host == "::1" || host == "0.0.0.0") return true;
    return !network_locked();
}

void lock_down_child_environment() {
    if (!network_locked()) return;
    const auto set = [](const char* name, const char* value) {
#ifdef _WIN32
        _putenv_s(name, value);
#else
        ::setenv(name, value, 1);
#endif
    };
    for (const char* name : {"HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY",
                             "http_proxy", "https_proxy", "all_proxy"})
        set(name, "http://127.0.0.1:9");
    set("NO_PROXY", "localhost,127.0.0.1,::1");
    set("no_proxy", "localhost,127.0.0.1,::1");
    set("GIT_ALLOW_PROTOCOL", "file");
}

}  // namespace agent
}  // namespace chudware
