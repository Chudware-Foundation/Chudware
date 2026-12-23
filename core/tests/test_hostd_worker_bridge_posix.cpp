// What a crashed worker leaves behind on POSIX. The production bridge is included below and
// starts this same program as its worker; the log and integrity replacements are test-only.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <nlohmann/json.hpp>
#define private public
#include "hostd/worker_bridge.h"
#undef private
#include "hostd/worker_bridge.cpp"

namespace hostd {
Log& log() { static Log instance; return instance; }
void Log::line(const char*, ...) {}
}
namespace chudware::security {
IntegrityResult verifyInstalledPayload(const std::filesystem::path&, VerifyMode) {
    IntegrityResult result; result.ok = true; return result;
}
}

namespace {
using Json = nlohmann::json;
void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

// Running, and not merely waiting for its new parent to collect it.
bool alive(pid_t pid) {
    if (::kill(pid, 0) != 0) return false;
#ifdef __linux__
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::string text;
    std::getline(stat, text);  // empty, not a throw, when the process ends before this read
    const auto end = text.rfind(')');
    return end != std::string::npos && end + 2 < text.size() && text[end + 2] != 'Z';
#else
    return true;
#endif
}
bool endsWithin(pid_t pid, int ms) {
    for (; ms > 0; ms -= 10) {
        if (!alive(pid)) return true;
        ::usleep(10000);
    }
    return !alive(pid);
}

int worker() {
    std::string line;
    while (std::getline(std::cin, line)) {
        const auto request = Json::parse(line);
        const std::string method = request.at("method");
        const auto params = request.value("params", Json::object());
        if (method == "shutdown") break;
        if (method == "fixture_crash" || params.value("crash", false)) ::_exit(23);
        Json result{{"pid", ::getpid()}};
        if (method == "worker_control_info")
            result = {{"transport", "unix"}, {"endpoint", "/unused"}, {"token", std::string(64, 'a')}};
        if (method == "fixture_helper") {
            const pid_t helper = ::fork();
            if (helper == 0) {
                if (params.value("own_session", false)) ::setsid();
                if (!params.value("keep_stdout", false)) ::close(STDOUT_FILENO);
                for (;;) ::pause();
            }
            if (params.value("own_session", false))
                while (::getpgid(helper) != helper) ::usleep(1000);
            result["helper"] = helper;
        }
        std::cout << Json{{"id", request.at("id")}, {"ok", true}, {"result", result}}.dump() << std::endl;
    }
    return 0;
}

Json call(const std::string& method, const Json& params = Json::object()) {
    Json result; std::string error;
    require(hostd::WorkerBridge::general().call(method, params, result, error, 5000),
            method + ": " + error);
    return result;
}

void stragglers() {
    auto& lane = hostd::WorkerBridge::general();
    Json result; std::string error;
    // The worker dies during a call: its end shows as a closed pipe, or, when a helper still
    // holds the pipe open, only as an ended process.
    for (const bool keepStdout : {false, true}) {
        const pid_t helper = call("fixture_helper", {{"keep_stdout", keepStdout}}).at("helper");
        require(!lane.call("fixture_crash", {}, result, error, 5000), "a crash was reported as success");
        require(endsWithin(helper, 2000), std::string("a helper outlived its crashed worker") +
                                              (keepStdout ? " (stdout held)" : ""));
        lane.nextStart_ = {};
    }
    // It dies between calls: the next call finds out, and is answered by a new worker.
    lane.quickLosses_ = 0;
    const auto idle = call("fixture_helper");
    ::kill(idle.at("pid").get<pid_t>(), SIGKILL);
    require(call("fixture").at("pid") != idle.at("pid"), "the lost worker was not replaced");
    require(endsWithin(idle.at("helper"), 2000), "a helper outlived its idle worker's crash");
    // So does an agent turn, which was never sent to the ended worker. One that a worker had
    // received before it ended is not sent again.
    lane.quickLosses_ = 0;
    const pid_t gone = call("fixture").at("pid");
    ::kill(gone, SIGKILL);
    require(endsWithin(gone, 2000), "the idle worker did not end");
    require(call("agent_admin_turn", {{"run_id", "after-crash"}}).at("pid") != gone,
            "the turn went to the ended worker");
    lane.quickLosses_ = 0;
    require(!lane.call("agent_admin_turn", {{"run_id", "lost"}, {"crash", true}}, result, error, 5000) &&
                result.value("code", "") == "worker_lost_mid_turn", "a lost turn was sent again");
    lane.nextStart_ = {};
    // Long jobs run in a session of their own, and must survive.
    lane.quickLosses_ = 0;
    const pid_t job = call("fixture_helper", {{"own_session", true}}).at("helper");
    require(!lane.call("fixture_crash", {}, result, error, 5000), "a crash was reported as success");
    require(!endsWithin(job, 300), "a job in its own session was stopped with the worker");
    ::kill(job, SIGKILL);
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--module") return worker();
    ::signal(SIGPIPE, SIG_IGN);  // like hostd
    ::setenv("CHUDWARE_WORKER_BIN", chudware::platform::executablePath().c_str(), 1);
    int code = 0;
    try {
        stragglers();
        std::cout << "PASS worker bridge crash cleanup\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL worker bridge crash cleanup: " << error.what() << '\n';
        code = 1;
    }
    hostd::WorkerBridge::shutdownIfCreated();
    return code;
}
