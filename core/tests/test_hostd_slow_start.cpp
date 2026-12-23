// A client waits for the hostd it started, however late that one answers, and starts no second
// one meanwhile. This program is its own stand-in for hostd: it needs no engine.
#include "../../services/ipc/ipc_client.h"
#include "../../services/ipc/ipc_discovery.h"
#include "../../services/ipc/ipc_transport.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using nlohmann::json;

namespace {

int g_failures = 0;
#define CHECK(ok)                                                                    \
    do {                                                                             \
        if (!(ok)) {                                                                 \
            ++g_failures;                                                            \
            std::cerr << "FAILED line " << __LINE__ << ": " #ok "\n";                \
        }                                                                            \
    } while (0)

void setEnv(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

std::string env(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

int starts(const fs::path& dir) {
    int count = 0;
    for (const auto& entry : fs::directory_iterator(dir))
        count += entry.path().filename().string().rfind("start-", 0) == 0;
    return count;
}

// SLOW_START_MODE: "late" binds after SLOW_START_MS, "silent" binds at once and accepts after
// SLOW_START_MS, "crash-once" ends at its first start and serves at its second.
int standIn() {
    const fs::path dir = fs::u8path(env("SLOW_START_DIR"));
    std::ofstream(dir / ("start-" + std::to_string(getpid()))) << "x";
    const std::string mode = env("SLOW_START_MODE");
    const auto delay = std::chrono::milliseconds(std::atoi(env("SLOW_START_MS").c_str()));
    if (mode == "crash-once" && starts(dir) == 1) return 3;
    if (mode == "late") std::this_thread::sleep_for(delay);
    const std::string key = chudware_ipc::instanceKey("");
    chudware_ipc::SingleInstance instance;
    chudware_ipc::IpcListener listener;
    std::string err;
    if (!instance.acquire(chudware_ipc::lockPath(key), err)) return 0;
    if (!listener.listen(chudware_ipc::socketPath(key), err)) return 1;
    if (mode == "silent") std::this_thread::sleep_for(delay);
    const auto until = Clock::now() + std::chrono::seconds(20);
    while (Clock::now() < until && !fs::exists(dir / "stop")) {
        chudware_ipc::IpcConn conn = listener.accept(100);
        std::string line;
        while (conn.valid() && !conn.eof() && !fs::exists(dir / "stop")) {
            if (!conn.readLine(line, 100)) continue;
            const json request = json::parse(line, nullptr, false);
            if (request.is_object() && request.contains("id"))
                conn.writeLine(json{{"id", request["id"]},
                                    {"result", {{"ok", true}, {"state", "ready"}}}}.dump());
        }
    }
    return 0;
}

struct Case {
    fs::path dir;
    chudware_ipc::EngineClient client;
    chudware_ipc::EngineClient::Options opts;
    std::string err;

    Case(const fs::path& root, const std::string& name, const std::string& mode, int ms)
        : dir(root / name) {
        fs::create_directories(dir);
        const std::string key = "slow-start-" + std::to_string(getpid()) + "-" + name;
        setEnv("CHUDWARE_INSTANCE_KEY", key);
        setEnv("SLOW_START_DIR", dir.u8string());
        setEnv("SLOW_START_MODE", mode);
        setEnv("SLOW_START_MS", std::to_string(ms));
        opts.clientKind = "gui";
    }
    ~Case() {
        client.disconnect();
        std::ofstream(dir / "stop") << "x";
        const auto until = Clock::now() + std::chrono::seconds(10);
        while (chudware_ipc::spawnedDaemonRunning() && Clock::now() < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(!chudware_ipc::spawnedDaemonRunning());
    }
    bool connect(int budgetMs) {
        opts.spawnBudgetMs = budgetMs;
        return client.connectOrSpawn(opts, err);
    }
};

double secondsOf(const std::function<void()>& run) {
    const auto from = Clock::now();
    run();
    return std::chrono::duration<double>(Clock::now() - from).count();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--version") {
        std::printf("chudware-hostd test\n");
        return 0;
    }
    if (!env("SLOW_START_DIR").empty()) return standIn();

    const fs::path root =
        fs::temp_directory_path() / ("chudware-slow-start-" + std::to_string(getpid()));
    fs::create_directories(root / "state");
#ifdef _WIN32
    setEnv("APPDATA", (root / "state").u8string());
#else
    setEnv("XDG_RUNTIME_DIR", (root / "state").u8string());
#endif
    setEnv("CHUDWARE_HOSTD_BIN", fs::absolute(argv[0]).u8string());

    {   // An attempt that gives up leaves the daemon starting; the next one waits for the same.
        Case late(root, "late", "late", 3000);
        CHECK(!late.connect(1000));
        CHECK(chudware_ipc::spawnedDaemonRunning());
        CHECK(!late.connect(500));
        CHECK(late.connect(20000));
        CHECK(starts(late.dir) == 1);
    }
    {   // Bound but silent for longer than one hello may take: still starting, not an error.
        Case silent(root, "silent", "silent", 7000);
        CHECK(silent.connect(20000));
        CHECK(starts(silent.dir) == 1);
    }
    {   // One that crashes at once is reported at once, so the caller can replace it.
        Case crash(root, "crash", "crash-once", 0);
        bool ok = true;
        CHECK(secondsOf([&] { ok = crash.connect(20000); }) < 5.0);
        CHECK(!ok);
        CHECK(crash.connect(20000));
        CHECK(starts(crash.dir) == 2);
    }

    std::error_code ec;
    fs::remove_all(root, ec);
    if (!g_failures) std::puts("hostd slow start: PASS");
    return g_failures ? 1 : 0;
}
