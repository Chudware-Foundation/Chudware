// test_mcp_clients.cpp — ctest for Settings -> AI -> Connect (core::mcp).
// Links the REAL src/core/mcp_clients.cpp and points it at a temporary home directory.
//
// Acceptance:
//   ✓ connect adds a chudware entry in each client's own format and keeps every other key
//   ✓ status reports detected / connected / current, and a changed server path is not current
//   ✓ the previous file is backed up; a file that does not parse is refused and left intact
//   ✓ Codex TOML keeps the user's other tables and replaces (never duplicates) the section
//   ✓ disconnect removes the chudware and legacy ai-cad entries and nothing else

#include "core/mcp_clients.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;
using nlohmann::json;
using namespace core::mcp;

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

static void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

static std::string read(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static std::string utf8(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

static size_t count(const std::string& hay, const std::string& needle) {
    size_t n = 0;
    for (size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) ++n;
    return n;
}

static fs::path freshHome(const char* name) {
    const fs::path home = fs::temp_directory_path() / "chudware_test_mcp_clients" / name;
    fs::remove_all(home);
    fs::create_directories(home);
    return home;
}

static ServerSpec spec(const std::string& command = "C:\\Program Files\\Chudware\\chudware-mcp.exe") {
    ServerSpec s;
    s.command = command;
    s.args = {"--module", "mcp"};
    s.env = {{"CHUDWARE_MCP_PROFILE", "lite"}};
    return s;
}

static void test_claude_code_keeps_other_keys() {
    const fs::path home = freshHome("claude");
    const fs::path cfg = home / ".claude.json";
    write(cfg, R"({"numStartups": 7, "mcpServers": {"other": {"command": "x"}}})");
    const std::string h = utf8(home);

    ClientStatus st = status(Client::ClaudeCode, spec(), h);
    CHECK(st.detected && !st.connected && !st.current);

    std::string err;
    CHECK(connect(Client::ClaudeCode, spec(), h, err));
    const json after = json::parse(read(cfg));
    CHECK(after["numStartups"] == 7);
    CHECK(after["mcpServers"]["other"]["command"] == "x");
    CHECK(after["mcpServers"]["chudware"]["command"] == spec().command);
    CHECK(after["mcpServers"]["chudware"]["args"] == json({"--module", "mcp"}));
    CHECK(after["mcpServers"]["chudware"]["env"]["CHUDWARE_MCP_PROFILE"] == "lite");
    CHECK(fs::exists(home / ".claude.json.chudware-bak"));

    st = status(Client::ClaudeCode, spec(), h);
    CHECK(st.connected && st.current);
    st = status(Client::ClaudeCode, spec("D:\\elsewhere\\chudware-mcp.exe"), h);
    CHECK(st.connected && !st.current);
}

static void test_unparseable_file_is_left_alone() {
    const fs::path home = freshHome("broken");
    const fs::path cfg = home / ".claude.json";
    const std::string original = R"({"mcpServers": {"other": {}},})";
    write(cfg, original);
    std::string err;
    CHECK(!connect(Client::ClaudeCode, spec(), utf8(home), err));
    CHECK(!err.empty());
    CHECK(read(cfg) == original);
    CHECK(!fs::exists(home / ".claude.json.chudware-bak"));
}

static void test_codex_toml_replaces_its_section() {
    const fs::path home = freshHome("codex");
#ifdef _WIN32
    _putenv_s("CODEX_HOME", "");
#else
    unsetenv("CODEX_HOME");
#endif
    const fs::path cfg = home / ".codex" / "config.toml";
    write(cfg, "model = \"gpt\"\n\n[mcp_servers.other]\ncommand = 'x'\n\n"
               "[mcp_servers.chudware]\ncommand = 'old'\n\n[mcp_servers.chudware.env]\nA = 'b'\n\n"
               "[profiles.fast]\nmodel = \"mini\"\n");
    const std::string h = utf8(home);
    CHECK(status(Client::Codex, spec(), h).connected);
    CHECK(!status(Client::Codex, spec(), h).current);

    std::string err;
    CHECK(connect(Client::Codex, spec(), h, err));
    std::string text = read(cfg);
    CHECK(count(text, "[mcp_servers.chudware") == 1);
    CHECK(count(text, "command = 'old'") == 0);
    CHECK(count(text, "A = 'b'") == 0);
    CHECK(count(text, "[mcp_servers.other]") == 1);
    CHECK(count(text, "[profiles.fast]") == 1);
    CHECK(count(text, "model = \"gpt\"") == 1);
    CHECK(count(text, "command = 'C:\\Program Files\\Chudware\\chudware-mcp.exe'") == 1);
    CHECK(count(text, "args = ['--module', 'mcp']") == 1);
    CHECK(count(text, "env = { CHUDWARE_MCP_PROFILE = 'lite' }") == 1);
    CHECK(status(Client::Codex, spec(), h).current);

    // A second connect changes nothing.
    CHECK(connect(Client::Codex, spec(), h, err));
    CHECK(read(cfg) == text);

    CHECK(disconnect(Client::Codex, h, err));
    text = read(cfg);
    CHECK(count(text, "chudware") == 0);
    CHECK(count(text, "[mcp_servers.other]") == 1);
    CHECK(count(text, "[profiles.fast]") == 1);
    CHECK(!status(Client::Codex, spec(), h).connected);
}

static void test_opencode_and_antigravity_shapes() {
    const fs::path home = freshHome("others");
#ifdef _WIN32
    _putenv_s("XDG_CONFIG_HOME", "");
#else
    unsetenv("XDG_CONFIG_HOME");
#endif
    const std::string h = utf8(home);
    CHECK(!status(Client::OpenCode, spec(), h).detected);
    CHECK(!status(Client::Antigravity, spec(), h).detected);

    const fs::path oc = home / ".config" / "opencode" / "opencode.jsonc";
    write(oc, "// my config\n{\n  \"theme\": \"dark\", // keep\n  \"mcp\": {\"ai-cad\": {}}\n}\n");
    write(home / ".gemini" / "antigravity" / "mcp_config.json", "");
    write(home / ".gemini" / "antigravity-ide" / "mcp_config.json", R"({"mcpServers": {}})");
    write(home / ".gemini" / "antigravity-backup" / "mcp_config.json", R"({"mcpServers": {}})");

    std::string err;
    CHECK(connect(Client::OpenCode, spec(), h, err));
    json cfg = json::parse(read(oc));
    CHECK(cfg["theme"] == "dark");
    CHECK(cfg["mcp"]["chudware"]["type"] == "local");
    CHECK(cfg["mcp"]["chudware"]["command"] == json({spec().command, "--module", "mcp"}));
    CHECK(cfg["mcp"]["chudware"]["environment"]["CHUDWARE_MCP_PROFILE"] == "lite");
    CHECK(cfg["mcp"].contains("ai-cad"));  // the legacy id stays until disconnect

    CHECK(connect(Client::Antigravity, spec(), h, err));
    const ClientStatus ag = status(Client::Antigravity, spec(), h);
    CHECK(ag.paths.size() == 2);  // never the backup profile
    CHECK(ag.detected && ag.connected && ag.current);
    CHECK(read(home / ".gemini" / "antigravity-backup" / "mcp_config.json") ==
          R"({"mcpServers": {}})");

    CHECK(disconnect(Client::OpenCode, h, err));
    cfg = json::parse(read(oc));
    CHECK(cfg["theme"] == "dark");
    CHECK(cfg["mcp"].empty());
    CHECK(disconnect(Client::Antigravity, h, err));
    CHECK(!status(Client::Antigravity, spec(), h).connected);
}

static void test_unavailable_server_refuses() {
    const fs::path home = freshHome("unavailable");
    ServerSpec s;
    s.unavailable = "nope";
    std::string err;
    CHECK(!connect(Client::ClaudeCode, s, utf8(home), err));
    CHECK(err == "nope");
    CHECK(!fs::exists(home / ".claude.json"));

    // Neither a packaged binary nor a source checkout: nothing to register.
    CHECK(!resolveServer(utf8(home), utf8(home / "python"), utf8(home))
               .unavailable.empty());
}

// An installed build registers the compiled server with the daemon and the engine library
// pinned: without the library, modelling calls answer "the engine is not loaded".
static void test_packaged_server_pins_daemon_and_engine() {
#ifdef _WIN32
    const char* names[] = {"sidecars/chudware-mcp.exe", "chudware-hostd.exe",
                           "libchudware.dll"};
#elif defined(__APPLE__)
    const char* names[] = {"chudware-mcp", "chudware-hostd", "libchudware.dylib"};
#else
    const char* names[] = {"chudware-mcp", "chudware-hostd", "libchudware.so"};
#endif
    const fs::path bin = freshHome("packaged") / "bin";
    fs::create_directories(bin);
    for (const char* name : names) write(bin / fs::u8path(name), "x");
    const ServerSpec s = resolveServer(utf8(bin), "", "");
    CHECK(s.unavailable.empty());
    CHECK(fs::u8path(s.command) == bin / fs::u8path(names[0]));  // compared as paths: the separators differ on Windows
    CHECK(s.env.count("CHUDWARE_HOSTD_BIN") == 1);
    CHECK(s.env.count("CHUDWARE_LIBCHUDWARE") == 1);
    if (s.env.count("CHUDWARE_LIBCHUDWARE"))
        CHECK(s.env.at("CHUDWARE_LIBCHUDWARE") == utf8(bin / names[2]));
}

#ifdef _WIN32
// An upgrade moves chudware-mcp.exe from beside the app into its sidecars folder. Entries
// that started it from the old place follow it; an entry naming another server stays.
static void test_entries_follow_the_moved_server() {
    const fs::path home = freshHome("moved");
    _putenv_s("APPDATA", "");  // never this machine's own Claude Desktop config
    _putenv_s("LOCALAPPDATA", "");
    const fs::path bin = home / "app";
    const ServerSpec old = spec(utf8(bin / "chudware-mcp.exe"));
    const ServerSpec moved = spec(utf8(bin / "sidecars" / "chudware-mcp.exe"));
    const std::string h = utf8(home);
    fs::create_directories(home / ".codex");
    fs::create_directories(home / ".config" / "opencode");
    std::string err;
    for (Client c : {Client::ClaudeCode, Client::Codex, Client::OpenCode})
        CHECK(connect(c, old, h, err));
    CHECK(connect(Client::Antigravity, spec("D:\\elsewhere\\chudware-mcp.exe"), h, err));

    updateMovedServer(moved, utf8(bin), h);
    for (Client c : {Client::ClaudeCode, Client::Codex, Client::OpenCode})
        CHECK(status(c, moved, h).current);
    CHECK(status(Client::Antigravity, spec("D:\\elsewhere\\chudware-mcp.exe"), h).current);

    ServerSpec unavailable;
    unavailable.unavailable = "Store";
    CHECK(connect(Client::ClaudeCode, old, h, err));
    updateMovedServer(unavailable, utf8(bin), h);
    CHECK(status(Client::ClaudeCode, old, h).current);
}

// Claude Desktop keeps its own config, in a different place for each kind of install.
static void test_claude_desktop_follows_the_moved_server() {
    const fs::path home = freshHome("desktop");
    _putenv_s("APPDATA", "");
    _putenv_s("LOCALAPPDATA", "");
    const fs::path bin = home / "app";
    const std::string old = utf8(bin / "chudware-mcp.exe");
    const ServerSpec moved = spec(utf8(bin / "sidecars" / "chudware-mcp.exe"));
    const char* file = "claude_desktop_config.json";
    const fs::path local = home / "AppData" / "Local";
    const fs::path cfgs[] = {
        home / "AppData" / "Roaming" / "Claude" / file,
        local / "Claude-Data" / "claude_abc" / file,
        local / "Packages" / "Claude_abc" / "LocalCache" / "Roaming" / "Claude" / file};
    json before = {{"preferences", {{"a", 1}}}};
    before["mcpServers"]["other"]["command"] = "x";
    before["mcpServers"]["chudware"] = {{"command", old}, {"args", {"--module", "mcp"}},
                                        {"cwd", "C:/keep"}, {"env", {{"MINE", "1"}}}};
    for (const fs::path& p : cfgs) write(p, before.dump());

    updateMovedServer(moved, utf8(bin), utf8(home));
    json want = before;
    want["mcpServers"]["chudware"]["command"] = moved.command;
    for (const fs::path& p : cfgs) CHECK(json::parse(read(p)) == want);

    // Another server's entry stays byte for byte, and no config is created.
    before["mcpServers"]["chudware"]["command"] = "D:/elsewhere/chudware-mcp.exe";
    write(cfgs[1], before.dump());
    fs::remove(cfgs[0]);
    updateMovedServer(moved, utf8(bin), utf8(home));
    CHECK(read(cfgs[1]) == before.dump());
    CHECK(!fs::exists(cfgs[0]));
}
#endif

#if !defined(_WIN32) && !defined(__APPLE__)
// A Linux package is registered through its launcher, which sets the library path and the
// engine identity; the bare server could neither load an engine nor find the app's.
static void test_linux_package_registers_its_launcher() {
    const fs::path root = freshHome("package");
    const fs::path bin = root / "usr" / "bin";
    fs::create_directories(bin);
    for (const char* name : {"chudware-mcp", "chudware-hostd"}) std::ofstream(bin / name) << "x";
    std::ofstream(root / "AppRun") << "x";
    const ServerSpec s = resolveServer(utf8(bin), "", "");
    CHECK(s.unavailable.empty());
    CHECK(s.command == utf8(root / "AppRun"));
    CHECK(s.args == std::vector<std::string>{"--mcp"});
    CHECK(s.env.count("CHUDWARE_HOSTD_BIN") == 0);
}
#endif

int main() {
    test_claude_code_keeps_other_keys();
    test_unparseable_file_is_left_alone();
    test_codex_toml_replaces_its_section();
    test_opencode_and_antigravity_shapes();
    test_unavailable_server_refuses();
    test_packaged_server_pins_daemon_and_engine();
#ifdef _WIN32
    test_entries_follow_the_moved_server();
    test_claude_desktop_follows_the_moved_server();
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
    test_linux_package_registers_its_launcher();
#endif
    fs::remove_all(fs::temp_directory_path() / "chudware_test_mcp_clients");
    if (g_failures) {
        std::printf("test_mcp_clients: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("test_mcp_clients: all checks passed\n");
    return 0;
}
