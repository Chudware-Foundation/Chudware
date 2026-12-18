// hostd's Windows agent supervisor. The production source is included below; its integrity
// check and log are replaced here. `--agent` makes this program the agent it spawns.
#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "hostd/child_supervisor_win.cpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace hostd {
Log& log() { static Log instance; return instance; }
void Log::line(const char*, ...) {}
}  // namespace hostd
namespace chudware::security {
IntegrityResult verifyInstalledPayload(const std::filesystem::path&, VerifyMode) {
    IntegrityResult result;
    result.ok = true;
    return result;
}
}  // namespace chudware::security

namespace {
template <class F> bool eventually(F done) {
    for (int i = 0; i < 600; ++i) {
        if (done()) return true;
        Sleep(50);
    }
    return false;
}
}  // namespace

TEST_CASE("an agent inherits its own stdio and nothing else") {
    const auto dir = std::filesystem::temp_directory_path() /
        ("chudware-child-supervisor-" + std::to_string(GetCurrentProcessId()));
    {
        hostd::ChildSupervisor supervisor;
        supervisor.setLogDir(dir.u8string());
        supervisor.start();

        // Stands in for a handle another daemon thread has open during the spawn.
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        HANDLE reader = nullptr, writer = nullptr;
        REQUIRE(CreatePipe(&reader, &writer, &inheritable, 0));

        nlohmann::json result;
        bool isError = false;
        REQUIRE(supervisor.handleMethod(1, "agent_spawn",
            {{"argv", {chudware::platform::executablePath(), "--agent"}}}, result, isError));
        CloseHandle(writer);
        INFO(result.dump());
        REQUIRE_FALSE(isError);

        const auto log = std::filesystem::u8path(result.at("log").get<std::string>());
        CHECK(eventually([&] {
            std::ifstream file(log, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(file), {}) == "out err";
        }));
        // Still running, so a copy of the write end in the agent would keep the pipe open.
        CHECK(supervisor.aliveCount() == 1);
        const BOOL open = PeekNamedPipe(reader, nullptr, 0, nullptr, nullptr, nullptr);
        const DWORD error = GetLastError();
        CHECK_FALSE(open);
        CHECK(error == ERROR_BROKEN_PIPE);
        CloseHandle(reader);

        nlohmann::json stopped;
        CHECK(supervisor.handleMethod(1, "agent_stop",
            {{"child_id", result.at("child_id")}, {"force", true}}, stopped, isError));
        CHECK(eventually([&] { return supervisor.aliveCount() == 0; }));
    }
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--agent") {
        std::fputs("out ", stdout);
        std::fflush(stdout);
        std::fputs("err", stderr);
        std::fflush(stderr);
        Sleep(INFINITE);
    }
    return doctest::Context(argc, argv).run();
}
