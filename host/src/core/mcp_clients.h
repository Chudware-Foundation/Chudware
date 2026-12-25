// mcp_clients.h — register the Chudware MCP server with external AI coding clients.
//
// Settings -> AI -> Connect writes a "chudware" server entry into each client's own
// per-user config file, so the client can drive the same engine the GUI uses:
//
//   Claude Code   ~/.claude.json                       {"mcpServers": {...}}
//   Codex         ~/.codex/config.toml ($CODEX_HOME)   [mcp_servers.chudware]
//   Antigravity   ~/.gemini/antigravity*/mcp_config.json {"mcpServers": {...}}
//   opencode      ~/.config/opencode/opencode.json(c)  {"mcp": {...}}
//
// Writes are non-destructive: every other key in the file is kept, the file is copied to
// <file>.chudware-bak before it changes, and a file that does not parse is left alone.
// No ImGui, GL or AppState: unit-tested by tests/test_mcp_clients.cpp.
#pragma once

#include <map>
#include <string>
#include <vector>

namespace core::mcp {

// How a client starts the server. `unavailable` is non-empty when this build cannot be
// registered (it says why); the other fields are then unset.
struct ServerSpec {
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    std::string unavailable;
};

// The packaged chudware-mcp binary when there is one, beside the executable (on Windows in
// the sidecars folder there); otherwise the source server under `python` with
// `appDir` on PYTHONPATH (a developer checkout).
ServerSpec resolveServer(const std::string& exeDir, const std::string& python,
                         const std::string& appDir);

enum class Client { ClaudeCode, Codex, Antigravity, OpenCode };
inline constexpr Client kClients[] = {Client::ClaudeCode, Client::Codex, Client::Antigravity,
                                      Client::OpenCode};

const char* clientName(Client c);

struct ClientStatus {
    Client client;
    std::vector<std::string> paths;  // config file(s) Connect writes
    bool detected = false;           // the client has left a footprint on this machine
    bool connected = false;          // every config file carries a chudware entry
    bool current = false;            // ...and each entry matches `spec`
};

// The user's home directory (USERPROFILE on Windows, HOME elsewhere); "" when unset.
std::string homeDir();

ClientStatus status(Client c, const ServerSpec& spec, const std::string& home);

// Both return false with `err` set when a config file could not be read, parsed or written;
// files handled before the failure keep their change.
bool connect(Client c, const ServerSpec& spec, const std::string& home, std::string& err);
bool disconnect(Client c, const std::string& home, std::string& err);

// Windows releases before the standalone sidecars folder kept chudware-mcp.exe beside the
// executable in `exeDir`, and an upgrade removes it. Every client entry that still starts the
// server from there is rewritten to `spec`; entries naming any other server are left alone,
// and so is everything when `spec` is unavailable. Claude Desktop's entry, which the installer
// scripts write, gets the new command and keeps the rest. A no-op elsewhere.
void updateMovedServer(const ServerSpec& spec, const std::string& exeDir,
                       const std::string& home);

}  // namespace core::mcp
