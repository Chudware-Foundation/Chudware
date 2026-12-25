// mcp_clients.cpp — see mcp_clients.h.
#include "core/mcp_clients.h"
#include "util/platform_paths.h"  // packagedApp

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

namespace core::mcp {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::ordered_json;  // keep the client's own key order on rewrite

constexpr const char* kServer = "chudware";
constexpr const char* kLegacyServer = "ai-cad";  // pre-rename id; removed on disconnect only

fs::path toPath(const std::string& utf8) { return fs::u8path(utf8); }
std::string toUtf8(const fs::path& p) {
    const auto u = p.u8string();  // std::string in C++17, std::u8string in C++20
    return std::string(u.begin(), u.end());
}

std::string envOr(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

bool isFile(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

bool isDir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

bool readText(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// Back up the existing file, then replace it through a temporary so a failed write never
// leaves a truncated config behind.
bool writeText(const fs::path& p, const std::string& text, std::string& err) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    if (isFile(p)) {
        fs::path bak = p;
        bak += ".chudware-bak";
        fs::copy_file(p, bak, fs::copy_options::overwrite_existing, ec);
        if (ec) {
            err = "could not back up " + toUtf8(p) + ": " + ec.message();
            return false;
        }
    }
    fs::path tmp = p;
    tmp += ".chudware-tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out.flush()) {
            err = "could not write " + toUtf8(tmp);
            return false;
        }
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        err = "could not replace " + toUtf8(p) + ": " + ec.message();
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// ---- JSON clients -------------------------------------------------------------------------

// A missing or empty file is an empty object. False when the file exists but is not a JSON
// object (comments are accepted: opencode.jsonc).
bool loadJson(const fs::path& p, Json& out, std::string& err) {
    out = Json::object();
    if (!isFile(p)) return true;
    std::string text;
    if (!readText(p, text)) {
        err = "could not read " + toUtf8(p);
        return false;
    }
    if (text.find_first_not_of(" \t\r\n") == std::string::npos) return true;
    Json parsed = Json::parse(text, nullptr, /*allow_exceptions=*/false, /*ignore_comments=*/true);
    if (!parsed.is_object()) {
        err = toUtf8(p) + " is not valid JSON; left unchanged";
        return false;
    }
    out = std::move(parsed);
    return true;
}

Json envJson(const ServerSpec& spec) {
    Json env = Json::object();
    for (const auto& [k, v] : spec.env) env[k] = v;
    return env;
}

Json stdioEntry(const ServerSpec& spec) {
    return Json{{"type", "stdio"}, {"command", spec.command}, {"args", spec.args},
                {"env", envJson(spec)}};
}

Json openCodeEntry(const ServerSpec& spec) {
    Json command = Json::array({spec.command});
    for (const auto& a : spec.args) command.push_back(a);
    return Json{{"type", "local"}, {"command", command}, {"enabled", true},
                {"environment", envJson(spec)}};
}

// ---- Codex (TOML) -------------------------------------------------------------------------

// A literal string needs no escaping, which suits Windows paths; fall back to a basic string
// only when the value itself holds a single quote.
std::string tomlString(const std::string& s) {
    if (s.find('\'') == std::string::npos && s.find('\n') == std::string::npos)
        return "'" + s + "'";
    std::string out = "\"";
    for (char c : s) {
        if (c == '\\' || c == '"') out += '\\';
        if (c == '\n') { out += "\\n"; continue; }
        out += c;
    }
    return out + "\"";
}

std::string codexSection(const ServerSpec& spec) {
    std::string s = std::string("[mcp_servers.") + kServer + "]\n";
    s += "command = " + tomlString(spec.command) + "\n";
    s += "args = [";
    for (size_t i = 0; i < spec.args.size(); ++i)
        s += (i ? ", " : "") + tomlString(spec.args[i]);
    s += "]\n";
    if (!spec.env.empty()) {
        s += "env = { ";
        bool first = true;
        for (const auto& [k, v] : spec.env) {
            s += (first ? "" : ", ") + k + " = " + tomlString(v);
            first = false;
        }
        s += " }\n";
    }
    s += "startup_timeout_sec = 60\n";
    return s;
}

std::string trimmed(const std::string& line) {
    const size_t b = line.find_first_not_of(" \t\r");
    if (b == std::string::npos) return {};
    const size_t e = line.find_last_not_of(" \t\r");
    return line.substr(b, e - b + 1);
}

// True for the header of `[mcp_servers.<name>]` or one of its sub-tables.
bool isServerHeader(const std::string& line, const char* name) {
    const std::string t = trimmed(line);
    const std::string base = std::string("[mcp_servers.") + name;
    if (t.compare(0, base.size(), base) != 0) return false;
    const char next = t.size() > base.size() ? t[base.size()] : '\0';
    return next == ']' || next == '.';
}

bool tomlHasServer(const std::string& text, const char* name) {
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
        if (isServerHeader(line, name)) return true;
    return false;
}

// Drop the server's table and its sub-tables, each up to the next table header.
std::string tomlStripServer(const std::string& text, const char* name) {
    std::istringstream in(text);
    std::string out;
    bool skipping = false;
    for (std::string line; std::getline(in, line);) {
        const std::string t = trimmed(line);
        if (!t.empty() && t[0] == '[') skipping = isServerHeader(line, name);
        if (!skipping) out += line + "\n";
    }
    while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n')
        out.pop_back();
    return out;
}

// ---- per-client config files --------------------------------------------------------------

struct Target {
    fs::path path;
    bool toml = false;
    const char* key = "mcpServers";  // JSON object that holds the server entries
    bool openCode = false;
};

std::vector<fs::path> antigravityDirs(const fs::path& home) {
    std::vector<fs::path> dirs;
    std::error_code ec;
    for (fs::directory_iterator it(home / ".gemini", ec), end; !ec && it != end;
         it.increment(ec)) {
        const std::string name = toUtf8(it->path().filename());
        if (it->is_directory(ec) && name.rfind("antigravity", 0) == 0 &&
            name.find("backup") == std::string::npos)
            dirs.push_back(it->path());
    }
    return dirs;
}

fs::path codexHome(const fs::path& home) {
    const std::string custom = envOr("CODEX_HOME");
    return custom.empty() ? home / ".codex" : toPath(custom);
}

fs::path openCodeDir(const fs::path& home) {
    const std::string xdg = envOr("XDG_CONFIG_HOME");
    return (xdg.empty() ? home / ".config" : toPath(xdg)) / "opencode";
}

std::vector<Target> targets(Client c, const fs::path& home) {
    switch (c) {
    case Client::ClaudeCode:
        return {{home / ".claude.json"}};
    case Client::Codex:
        return {{codexHome(home) / "config.toml", /*toml=*/true}};
    case Client::Antigravity: {
        std::vector<Target> out;
        for (const fs::path& dir : antigravityDirs(home)) out.push_back({dir / "mcp_config.json"});
        if (out.empty()) out.push_back({home / ".gemini" / "antigravity" / "mcp_config.json"});
        return out;
    }
    case Client::OpenCode: {
        const fs::path dir = openCodeDir(home);
        const bool jsonc = isFile(dir / "opencode.jsonc");
        return {{dir / (jsonc ? "opencode.jsonc" : "opencode.json"), false, "mcp", true}};
    }
    }
    return {};
}

bool detected(Client c, const fs::path& home) {
    switch (c) {
    case Client::ClaudeCode:  return isFile(home / ".claude.json") || isDir(home / ".claude");
    case Client::Codex:       return isDir(codexHome(home));
    case Client::Antigravity: return !antigravityDirs(home).empty();
    case Client::OpenCode:    return isDir(openCodeDir(home));
    }
    return false;
}

Json entryFor(const Target& t, const ServerSpec& spec) {
    return t.openCode ? openCodeEntry(spec) : stdioEntry(spec);
}

}  // namespace

const char* clientName(Client c) {
    switch (c) {
    case Client::ClaudeCode:  return "Claude Code";
    case Client::Codex:       return "Codex";
    case Client::Antigravity: return "Antigravity";
    case Client::OpenCode:    return "opencode";
    }
    return "";
}

std::string homeDir() {
#ifdef _WIN32
    return envOr("USERPROFILE");
#else
    return envOr("HOME");
#endif
}

ServerSpec resolveServer(const std::string& exeDir, const std::string& python,
                         const std::string& appDir) {
    ServerSpec spec;
#ifdef _WIN32
    // In the sidecars folder it shares with the worker (packaging/windows/build_sidecars.ps1).
    const fs::path mcpName = fs::path("sidecars") / "chudware-mcp.exe";
    const char* hostdName = "chudware-hostd.exe";
    const char* engineName = "libchudware.dll";
    if (chudware::platform::packagedApp()) {
        spec.unavailable = "Not available in the Microsoft Store version, because Windows does "
                           "not let other programs start files inside it. Use the installer from "
                           "chudware.com for this.";
        return spec;
    }
#else
    const fs::path mcpName = "chudware-mcp";
    const char* hostdName = "chudware-hostd";
#ifdef __APPLE__
    const char* engineName = "libchudware.dylib";
#else
    const char* engineName = "libchudware.so";
#endif
    // An AppImage is mounted at a different path on every launch, so nothing inside it can
    // be registered with another program.
    if (!envOr("APPIMAGE").empty() && !envOr("APPDIR").empty()) {
        spec.unavailable = "Not available when Chudware runs from an AppImage, because its "
                           "files move on every launch. Install the .deb or .rpm package.";
        return spec;
    }
#endif
    const fs::path bin = toPath(exeDir);
    // Capable external agents get the lite surface: every CAD and simulation tool without
    // the supervision scaffolding meant for small local models.
    spec.env["CHUDWARE_MCP_PROFILE"] = "lite";
#ifdef __linux__
    // A package's launcher sets up the environment the app itself runs with; without its
    // library path the server cannot load an engine.
    const fs::path launcher = bin.parent_path().parent_path() / "AppRun";
    if (isFile(bin / mcpName) && isFile(launcher)) {
        spec.command = toUtf8(launcher);
        spec.args = {"--mcp"};
        return spec;
    }
#endif
    // Pinning the daemon makes the client and the GUI share one engine instance.
    if (isFile(bin / hostdName)) spec.env["CHUDWARE_HOSTD_BIN"] = toUtf8(bin / hostdName);
    // The server also loads the engine in-process (the op vocabulary); it does not search
    // beside its own executable. Linux packages keep the engine in ../lib.
    for (const fs::path& engine : {bin / engineName, bin.parent_path() / "lib" / engineName}) {
        if (isFile(engine)) {
            spec.env["CHUDWARE_LIBCHUDWARE"] = toUtf8(engine);
            break;
        }
    }

    if (isFile(bin / mcpName)) {
        spec.command = toUtf8(bin / mcpName);
        spec.args = {"--module", "mcp"};
        return spec;
    }
    if (!isFile(toPath(python)) || !isFile(toPath(appDir) / "services" / "mcp" / "server.py")) {
        spec = ServerSpec{};
        spec.unavailable = "The Chudware MCP server is missing from this installation. "
                           "Reinstall Chudware.";
        return spec;
    }
    spec.command = python;
    spec.args = {"-m", "services.mcp.server"};
    spec.env["PYTHONPATH"] = appDir;  // clients start the server outside the checkout
    return spec;
}

ClientStatus status(Client c, const ServerSpec& spec, const std::string& home) {
    ClientStatus st;
    st.client = c;
    const fs::path h = toPath(home);
    st.detected = !home.empty() && detected(c, h);
    st.connected = st.current = !home.empty();
    for (const Target& t : targets(c, h)) {
        st.paths.push_back(toUtf8(t.path));
        bool has = false, same = false;
        if (t.toml) {
            std::string text;
            if (readText(t.path, text)) {
                has = tomlHasServer(text, kServer);
                same = has && text.find(codexSection(spec)) != std::string::npos;
            }
        } else {
            Json cfg;
            std::string err;
            if (loadJson(t.path, cfg, err) && cfg.contains(t.key) && cfg[t.key].is_object() &&
                cfg[t.key].contains(kServer)) {
                has = true;
                same = cfg[t.key][kServer] == entryFor(t, spec);
            }
        }
        st.connected = st.connected && has;
        st.current = st.current && same;
    }
    return st;
}

namespace {

bool connectTarget(const Target& t, const ServerSpec& spec, std::string& err) {
    if (t.toml) {
        std::string text;
        if (isFile(t.path) && !readText(t.path, text)) {
            err = "could not read " + toUtf8(t.path);
            return false;
        }
        std::string next = tomlStripServer(text, kServer);
        if (!next.empty()) next += "\n";
        next += codexSection(spec);
        return next == text || writeText(t.path, next, err);
    }
    Json cfg;
    if (!loadJson(t.path, cfg, err)) return false;
    if (!cfg.contains(t.key) || !cfg[t.key].is_object()) cfg[t.key] = Json::object();
    const Json entry = entryFor(t, spec);
    if (cfg[t.key].contains(kServer) && cfg[t.key][kServer] == entry) return true;
    cfg[t.key][kServer] = entry;
    return writeText(t.path, cfg.dump(2) + "\n", err);
}

#ifdef _WIN32
// True when the target's chudware entry starts the server from `program`.
bool startsServerFrom(const Target& t, const std::string& program) {
    if (t.toml) {
        std::string text;
        return readText(t.path, text) && tomlHasServer(text, kServer) &&
               text.find("command = " + tomlString(program)) != std::string::npos;
    }
    Json cfg;
    std::string err;
    if (!loadJson(t.path, cfg, err) || !cfg.contains(t.key) || !cfg[t.key].is_object() ||
        !cfg[t.key].contains(kServer) || !cfg[t.key][kServer].is_object())
        return false;
    const Json& entry = cfg[t.key][kServer];
    if (!entry.contains("command")) return false;
    const Json& command = entry["command"];
    if (t.openCode) return command.is_array() && !command.empty() && command[0] == program;
    return command == program;
}

// Claude Desktop's config files: the plain install's, and those of Microsoft Store builds,
// which never read %APPDATA%/Claude (the same places as services/installer/register_mcp.py).
std::vector<Target> claudeDesktopTargets(const fs::path& home) {
    const char* name = "claude_desktop_config.json";
    const std::string roaming = envOr("APPDATA"), local = envOr("LOCALAPPDATA");
    const fs::path appData = roaming.empty() ? home / "AppData" / "Roaming" : toPath(roaming);
    const fs::path localData = local.empty() ? home / "AppData" / "Local" : toPath(local);
    std::vector<Target> out{{appData / "Claude" / name}};
    std::error_code ec;
    for (fs::directory_iterator it(localData / "Claude-Data", ec), end; !ec && it != end;
         it.increment(ec))
        if (toUtf8(it->path().filename()).rfind("claude_", 0) == 0)
            out.push_back({it->path() / name});
    ec.clear();
    for (fs::directory_iterator it(localData / "Packages", ec), end; !ec && it != end;
         it.increment(ec))
        if (toUtf8(it->path().filename()).rfind("Claude_", 0) == 0)
            out.push_back({it->path() / "LocalCache" / "Roaming" / "Claude" / name});
    return out;
}
#endif

}  // namespace

bool connect(Client c, const ServerSpec& spec, const std::string& home, std::string& err) {
    if (!spec.unavailable.empty()) { err = spec.unavailable; return false; }
    if (home.empty()) { err = "no home directory"; return false; }
    for (const Target& t : targets(c, toPath(home)))
        if (!connectTarget(t, spec, err)) return false;
    return true;
}

void updateMovedServer(const ServerSpec& spec, const std::string& exeDir,
                       const std::string& home) {
#ifdef _WIN32
    if (!spec.unavailable.empty() || home.empty() || exeDir.empty()) return;
    const std::string old = toUtf8(toPath(exeDir) / "chudware-mcp.exe");
    if (spec.command == old) return;
    for (Client c : kClients) {
        for (const Target& t : targets(c, toPath(home))) {
            std::string err;
            if (startsServerFrom(t, old)) connectTarget(t, spec, err);
        }
    }
    // Settings does not manage Claude Desktop's entry, so only its command changes.
    for (const Target& t : claudeDesktopTargets(toPath(home))) {
        Json cfg;
        std::string err;
        if (!startsServerFrom(t, old) || !loadJson(t.path, cfg, err)) continue;
        cfg[t.key][kServer]["command"] = spec.command;
        writeText(t.path, cfg.dump(2) + "\n", err);
    }
#else
    (void)spec;
    (void)exeDir;
    (void)home;
#endif
}

bool disconnect(Client c, const std::string& home, std::string& err) {
    if (home.empty()) { err = "no home directory"; return false; }
    for (const Target& t : targets(c, toPath(home))) {
        if (!isFile(t.path)) continue;
        if (t.toml) {
            std::string text;
            if (!readText(t.path, text)) {
                err = "could not read " + toUtf8(t.path);
                return false;
            }
            const std::string next = tomlStripServer(tomlStripServer(text, kServer), kLegacyServer);
            if (tomlHasServer(text, kServer) || tomlHasServer(text, kLegacyServer))
                if (!writeText(t.path, next, err)) return false;
            continue;
        }
        Json cfg;
        if (!loadJson(t.path, cfg, err)) return false;
        if (!cfg.contains(t.key) || !cfg[t.key].is_object()) continue;
        const size_t removed = cfg[t.key].erase(kServer) + cfg[t.key].erase(kLegacyServer);
        if (removed && !writeText(t.path, cfg.dump(2) + "\n", err)) return false;
    }
    return true;
}

}  // namespace core::mcp
