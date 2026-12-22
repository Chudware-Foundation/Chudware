#include "ecad/kicad_libs.h"

#include "ecad/catalog_search.h"
#include "ecad/kicad.h"
#include "util/platform_paths.h"
#include "util/portable_ref.h"
#include "util/subprocess.h"
#include "util/thread_pool.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace chudware::ecad::kicad_libs {
namespace {
using nlohmann::json;
namespace fs = std::filesystem;

// Every path held in a string here is UTF-8: it ends up in JSON and in process arguments.
std::string env(const char* name) { return platform::environmentUtf8(name); }
std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}
std::string trim(std::string value) {
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1);
}
bool is_file(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}
bool is_dir(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec);
}
bool executable(const fs::path& path) {
    if (!is_file(path)) return false;
#ifndef _WIN32
    return ::access(path.c_str(), X_OK) == 0;
#else
    return true;
#endif
}
std::string exe_name(const std::string& name) {
#ifdef _WIN32
    return name + ".exe";
#else
    return name;
#endif
}
std::string absolute_path(const fs::path& path) {
    std::error_code ec;
    auto p = fs::absolute(path, ec);
    return (ec ? path : p).lexically_normal().u8string();
}
std::string find_on_path(const std::string& name) {
    if (name.empty()) return {};
    const fs::path requested = fs::u8path(name);
    if (requested.has_parent_path() || requested.is_absolute())
        return executable(requested) ? absolute_path(requested) : std::string();
#ifdef _WIN32
    constexpr char separator = ';';
#else
    constexpr char separator = ':';
#endif
    std::istringstream paths(env("PATH"));
    std::string part;
    while (std::getline(paths, part, separator)) {
        fs::path candidate = fs::u8path(part.empty() ? "." : part) / requested;
        if (executable(candidate)) return absolute_path(candidate);
#ifdef _WIN32
        if (candidate.extension().empty()) {
            candidate += ".exe";
            if (executable(candidate)) return absolute_path(candidate);
        }
#endif
    }
    return {};
}

std::vector<fs::path> default_bins() {
    std::vector<fs::path> bins;
#ifdef _WIN32
    std::vector<fs::path> roots;
    // LOCALAPPDATA/Programs is where KiCad's installer puts an "only for me" install.
    if (!env("LOCALAPPDATA").empty()) roots.push_back(fs::u8path(env("LOCALAPPDATA")) / "Programs");
    for (const char* variable : {"ProgramFiles", "ProgramFiles(x86)"})
        if (!env(variable).empty()) roots.push_back(fs::u8path(env(variable)));
    for (const fs::path& root : roots) {
        const fs::path base = root / "KiCad";
        std::error_code ec;
        std::vector<fs::path> versions;
        for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_directory(ec)) versions.push_back(it->path());
        auto version_numbers = [](const fs::path& path) {
            const std::string name = path.filename().u8string();
            std::vector<unsigned long> numbers;
            for (std::size_t i = 0; i < name.size();) {
                if (!std::isdigit(static_cast<unsigned char>(name[i]))) { ++i; continue; }
                char* end = nullptr;
                numbers.push_back(std::strtoul(name.c_str() + i, &end, 10));
                i = static_cast<std::size_t>(end - name.c_str());
            }
            return numbers;
        };
        std::sort(versions.begin(), versions.end(), [&](const fs::path& a, const fs::path& b) {
            const auto av = version_numbers(a), bv = version_numbers(b);
            return av != bv ? av > bv : a > b;
        });
        for (const auto& version : versions) bins.push_back(version / "bin");
        bins.push_back(base / "bin");
    }
#elif defined(__APPLE__)
    bins.emplace_back("/Applications/KiCad/KiCad.app/Contents/MacOS");
    bins.emplace_back("/Applications/KiCad.app/Contents/MacOS");
    bins.emplace_back("/opt/homebrew/bin");
    bins.emplace_back("/usr/local/bin");
    bins.emplace_back("/usr/bin");
#else
    // /app is the KiCad Flatpak's prefix when Chudware runs in the same sandbox.
    bins.emplace_back("/usr/bin");
    bins.emplace_back("/usr/local/bin");
    bins.emplace_back("/app/bin");
#endif
    return bins;
}

std::string first_directory(const std::vector<fs::path>& choices) {
    for (const auto& p : choices) if (!p.empty() && is_dir(p)) return absolute_path(p);
    return {};
}
Install detect_uncached() {
    Install result;
    const std::string cli_override = env("CHUDWARE_KICAD_CLI");
    const std::string dir_override = env("CHUDWARE_KICAD_DIR");
    if (!cli_override.empty()) {
        result.cli = find_on_path(cli_override);
    } else if (!dir_override.empty()) {
        const fs::path root = fs::u8path(dir_override);
        for (const auto& p : {root / "bin" / exe_name("kicad-cli"),
                              root / exe_name("kicad-cli"),
                              root / "Contents" / "MacOS" / exe_name("kicad-cli")}) {
            if (executable(p)) { result.cli = absolute_path(p); break; }
        }
    } else {
        result.cli = find_on_path(exe_name("kicad-cli"));
        if (result.cli.empty())
            for (const auto& bin : default_bins()) {
                const fs::path p = bin / exe_name("kicad-cli");
                if (executable(p)) { result.cli = absolute_path(p); break; }
            }
    }
    const fs::path bin = result.cli.empty() ? fs::path() : fs::u8path(result.cli).parent_path();
    const fs::path prefix = !dir_override.empty() ? fs::u8path(dir_override) : bin.parent_path();
    auto sibling = [&](const std::string& name) {
        const fs::path p = bin / exe_name(name);
        if (!bin.empty() && executable(p)) return absolute_path(p);
        return find_on_path(exe_name(name));
    };
    result.kicad = sibling("kicad");
    result.eeschema = sibling("eeschema");
    result.pcbnew = sibling("pcbnew");
    std::vector<fs::path> roots;
    if (!prefix.empty()) {
        roots.push_back(prefix / "share" / "kicad");
        roots.push_back(prefix / "share");
        roots.push_back(prefix / "Contents" / "SharedSupport");
        roots.push_back(prefix / "Contents" / "Resources");
    }
    if (!bin.empty()) {
        roots.push_back(bin.parent_path() / "share" / "kicad");
        roots.push_back(bin.parent_path() / "SharedSupport");
        roots.push_back(bin.parent_path() / "Resources");
    }
#ifdef __APPLE__
    roots.emplace_back("/Applications/KiCad/KiCad.app/Contents/SharedSupport");
    roots.emplace_back("/Applications/KiCad/KiCad.app/Contents/Resources");
#else
    roots.emplace_back("/usr/share/kicad");
    roots.emplace_back("/usr/local/share/kicad");
    roots.emplace_back("/app/share/kicad");
#endif
    auto data_dir = [&](const char* variable, const char* name) {
        const std::string override_dir = env(variable);
        if (!override_dir.empty()) return absolute_path(fs::u8path(override_dir));
        std::vector<fs::path> candidates;
        for (const auto& root : roots) {
            candidates.push_back(root / name);
            candidates.push_back(root / "kicad" / name);
        }
        return first_directory(candidates);
    };
    result.symbol_dir = data_dir("KICAD10_SYMBOL_DIR", "symbols");
    result.footprint_dir = data_dir("KICAD10_FOOTPRINT_DIR", "footprints");
    result.model_dir = data_dir("KICAD10_3DMODEL_DIR", "3dmodels");
    result.template_dir = data_dir("KICAD10_TEMPLATE_DIR", "template");
    if (!result.cli.empty()) {
        // A first run in a fresh HOME initialises KiCad's settings and can take
        // several seconds; stderr diagnostics share the stream, so take the
        // last line that looks like a version.
        util::ProcessOptions options;
        options.timeout = std::chrono::seconds(30);
        options.max_output_bytes = 16384;
        const auto process = util::run_process({result.cli, "version"}, options);
        if (!process.timed_out && process.exit_code == 0) {
            std::istringstream lines(process.output);
            for (std::string line; std::getline(lines, line);) {
                line = trim(line);
                if (!line.empty() && std::isdigit(static_cast<unsigned char>(line[0])) &&
                    line.find('.') != std::string::npos)
                    result.version = line;
            }
            result.found = !result.version.empty();
        }
    }
    return result;
}

thread_local std::string project_dir;
struct Stamp {
    bool exists = false;
    fs::file_time_type time{};
    std::uintmax_t size = 0;
    bool operator==(const Stamp& other) const {
        return exists == other.exists && (!exists || (time == other.time && size == other.size));
    }
};
Stamp stamp(const fs::directory_entry& file) {
    std::error_code ec;
    Stamp s;
    s.time = file.last_write_time(ec);
    if (ec) return s;
    s.size = file.file_size(ec);
    if (ec) return s;
    s.exists = true;
    return s;
}
Stamp stamp(const fs::path& path) {
    std::error_code ec;
    const fs::directory_entry file(path, ec);
    return ec ? Stamp{} : stamp(file);
}
std::optional<std::string> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return std::nullopt;
    const std::streamoff size = in.tellg();
    if (size < 0 || static_cast<std::uintmax_t>(size) > kicad::kMaxInputBytes) return std::nullopt;
    in.seekg(0);
    std::string text(static_cast<std::size_t>(size), '\0');
    if (!in.read(text.data(), static_cast<std::streamsize>(text.size()))) return std::nullopt;
    return text;
}
std::optional<json> parse_file(const fs::path& path) {
    const auto text = read_file(path);
    if (!text) return std::nullopt;
    try { return kicad::sexpr_parse(*text); }
    catch (const std::exception&) { return std::nullopt; }
}

std::string atom(const json& node, std::size_t index) {
    return node.is_array() && node.size() > index && node[index].is_string()
               ? node[index].get<std::string>() : std::string();
}
bool tagged(const json& node, const char* tag) { return atom(node, 0) == tag; }
int count_tag(const json& node, const char* tag) {
    if (!node.is_array()) return 0;
    int count = tagged(node, tag) ? 1 : 0;
    for (const auto& item : node) if (item.is_array()) count += count_tag(item, tag);
    return count;
}
struct SymbolRange {
    std::streamoff start;
    std::size_t length;
};
struct SymbolNode { json node; SymbolRange range; };
using SymbolNodes = std::map<std::string, SymbolNode>;

// Installed libraries can exceed the importer's per-tree budget. Scan the
// outer list in chunks and feed one symbol at a time to the bounded parser.
// Only a declaration crossing a chunk boundary needs a temporary copy.
std::optional<SymbolNodes> parse_symbol_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    SymbolNodes nodes;
    constexpr std::string_view header = "(kicad_symbol_lib";
    std::size_t prefix = 0, depth = 0;
    bool quoted = false, escaped = false, block = false, bare = false, closed = false;
    std::streamoff offset = 0;
    std::string partial;
    std::vector<char> buffer(64 * 1024);
    while (in.read(buffer.data(), buffer.size()) || in.gcount() > 0) {
        const std::string_view text(buffer.data(), static_cast<std::size_t>(in.gcount()));
        std::size_t start = 0;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (prefix < header.size()) {
                if (!prefix && kicad::sexpr_space(c)) continue;
                if (c != header[prefix++]) return std::nullopt;
                depth = 1;
                continue;
            }
            if (closed) {
                if (!kicad::sexpr_space(c)) return std::nullopt;
                continue;
            }
            if (quoted) {
                if (escaped) escaped = false;
                else if (c == '\\') escaped = true;
                else if (c == '"') quoted = false;
                continue;
            }
            if (block) {
                if (c == '|') block = false;
                continue;
            }
            if (c == '"') { quoted = true; bare = false; continue; }
            if (c == '|' && !bare) { block = true; continue; }
            if (c != '(' && c != ')') {
                bare = !kicad::sexpr_space(c);
                continue;
            }
            bare = false;
            if (c == '(') {
                if (depth++ == 1) start = i;
            } else if (--depth == 0) {
                closed = true;
            } else if (depth == 1) {
                auto slice = text.substr(start, i - start + 1);
                const auto pos = offset + static_cast<std::streamoff>(start) -
                                 static_cast<std::streamoff>(partial.size());
                if (!partial.empty()) {
                    partial.append(slice);
                    slice = partial;
                }
                if (slice.size() > 7 && slice.substr(0, 7) == "(symbol" &&
                    kicad::sexpr_space(slice[7])) {
                    try {
                        json node = kicad::library_metadata(slice).node;
                        if (!tagged(node, "symbol")) return std::nullopt;
                        auto name = atom(node, 1);
                        if (!name.empty()) nodes[name] = {std::move(node), {pos, slice.size()}};
                    } catch (const std::exception&) { return std::nullopt; }
                }
                partial.clear();
            }
        }
        if (depth > 1) {
            if (text.size() - start > kicad::kMaxInputBytes - partial.size()) return std::nullopt;
            partial.append(text.substr(start));
        }
        offset += in.gcount();
    }
    if (in.bad() || !in.eof() || !closed) return std::nullopt;
    return nodes;
}
const json* child(const json& node, const char* tag) {
    if (node.is_array()) for (const auto& item : node) if (tagged(item, tag)) return &item;
    return nullptr;
}
std::string child_atom(const json& node, const char* tag) {
    const json* c = child(node, tag);
    return c ? atom(*c, 1) : std::string();
}
std::string property(const json& node, const std::string& name) {
    if (node.is_array()) for (const auto& item : node)
        if (tagged(item, "property") && atom(item, 1) == name) return atom(item, 2);
    return {};
}
// The variables a project's own library table may use: KiCad's library folders. A project comes
// from anyone, so nothing else of this process's environment goes into its paths.
bool kicad_path_variable(const std::string& name) {
    const auto ends_with = [&](const std::string& tail) {
        return name.size() > tail.size() &&
               name.compare(name.size() - tail.size(), tail.size(), tail) == 0;
    };
    return (name.rfind("KICAD", 0) == 0 && (ends_with("_DIR") || ends_with("_3RD_PARTY"))) ||
           name == "KISYSMOD" || name == "KISYS3DMOD" || name == "KICAD_PTEMPLATES";
}
// `user_table`: the table is the user's own (KiCad's configuration folder), not a project's.
std::string expanded(const std::string& uri, const Install& install, bool user_table) {
    auto variable = [&](const std::string& name) {
        if (name == "KIPRJMOD") return project_dir;
        if (!user_table && !kicad_path_variable(name)) return std::string();
        std::string value = env(name.c_str());
        if (!value.empty()) return value;
        if (name == "KICAD10_SYMBOL_DIR") return install.symbol_dir;
        if (name == "KICAD10_FOOTPRINT_DIR") return install.footprint_dir;
        if (name == "KICAD10_3DMODEL_DIR") return install.model_dir;
        if (name == "KICAD10_TEMPLATE_DIR") return install.template_dir;
        return value;
    };
    std::string result;
    for (std::size_t i = 0; i < uri.size();) {
        if (uri[i] == '$' && i + 1 < uri.size() &&
            (uri[i + 1] == '{' || uri[i + 1] == '(')) {
            const char closing = uri[i + 1] == '{' ? '}' : ')';
            const auto end = uri.find(closing, i + 2);
            if (end != std::string::npos) {
                const std::string name = uri.substr(i + 2, end - i - 2);
                const std::string value = variable(name);
                result += value.empty() ? uri.substr(i, end - i + 1) : value;
                i = end + 1;
                continue;
            }
        }
        if (uri[i] == '%') {
            const auto end = uri.find('%', i + 1);
            if (end != std::string::npos && end > i + 1) {
                const std::string name = uri.substr(i + 1, end - i - 1);
                const std::string value = variable(name);
                result += value.empty() ? uri.substr(i, end - i + 1) : value;
                i = end + 1;
                continue;
            }
        }
        result += uri[i++];
    }
    if (result.size() >= 2 && result[0] == '~' && (result[1] == '/' || result[1] == '\\')) {
        const std::string home = env("HOME").empty() ? env("USERPROFILE") : env("HOME");
        if (!home.empty()) result.replace(0, 1, home);
    }
    return result;
}
fs::path config_dir() {
#ifdef _WIN32
    return fs::u8path(env("APPDATA")) / "kicad" / "10.0";
#elif defined(__APPLE__)
    return fs::path(env("HOME")) / "Library" / "Preferences" / "kicad" / "10.0";
#else
    std::string config = env("XDG_CONFIG_HOME");
    if (config.empty()) config = (fs::path(env("HOME")) / ".config").string();
    return fs::path(config) / "kicad" / "10.0";
#endif
}
struct Lib { std::string nickname, uri, scope; };
// All three file caches use the same mutex. An active search keeps a
// shared reference, so invalidating a file never invalidates a reader.
template<class T>
class FileCache {
    struct Entry {
        std::string path;
        Stamp stamp;
        std::shared_ptr<const T> value;
        std::size_t bytes;
    };
    using List = std::list<Entry>;
    List files_;
    // The list owns the keys. Moving a node to the front preserves its address.
    std::unordered_map<std::string_view, typename List::iterator> index_;
    std::size_t bytes_ = 0;
    const std::size_t limit_;

    void remove(typename List::iterator entry) {
        bytes_ -= entry->bytes;
        index_.erase(entry->path);
        files_.erase(entry);
    }

public:
    explicit FileCache(std::size_t limit) : limit_(limit) {}
    FileCache(const FileCache&) = delete;
    FileCache& operator=(const FileCache&) = delete;

    std::shared_ptr<const T> get(const std::string& path, const Stamp& stamp) {
        auto it = index_.find(path);
        if (it == index_.end()) return {};
        if (!(it->second->stamp == stamp)) {
            remove(it->second);
            return {};
        }
        files_.splice(files_.begin(), files_, it->second);
        return it->second->value;
    }

    void put(const std::string& path, const Stamp& stamp, const std::shared_ptr<const T>& value,
             std::size_t payload) {
        // Include the path and a conservative allowance for list/map nodes.
        const auto bytes = sizeof(Entry) + 128 + path.size() + payload;
        if (bytes > limit_) return;
        auto it = index_.find(path);
        if (it != index_.end()) remove(it->second);
        while (bytes_ > limit_ - bytes) remove(std::prev(files_.end()));
        files_.push_front({path, stamp, value, bytes});
        try { index_.emplace(files_.front().path, files_.begin()); }
        catch (...) { files_.pop_front(); throw; }
        bytes_ += bytes;
    }
};

using Table = std::vector<std::pair<std::string, std::string>>;
struct SymbolFile {
    Stamp stamp;
    std::vector<SymbolSummary> symbols;
    std::vector<SymbolRange> ranges;  // same order as symbols, sorted by name

    std::size_t bytes() const {
        std::size_t n = sizeof(*this) + symbols.capacity() * sizeof(SymbolSummary) +
                        ranges.capacity() * sizeof(SymbolRange);
        for (const auto& s : symbols) {
            n += s.name.capacity() + s.description.capacity() + s.prefix.capacity() +
                 s.footprint.capacity() + s.keywords.capacity() * sizeof(std::string);
            for (const auto& word : s.keywords) n += word.capacity();
        }
        return n;
    }
};
struct FootprintInfo {
    std::string description, tags;
    int pads = -1;
};
std::mutex cache_mutex;
FileCache<Table> table_cache(2u << 20);
FileCache<SymbolFile> symbol_cache(32u << 20);
FileCache<FootprintInfo> footprint_cache(16u << 20);

std::shared_ptr<const Table> table_entries(const fs::path& path) {
    const std::string key = path.u8string();
    const Stamp current = stamp(path);
    if (auto cached = table_cache.get(key, current)) return cached;
    auto entries = std::make_shared<Table>();
    if (current.exists) {
        const auto tree = parse_file(path);
        if (tree && (tagged(*tree, "sym_lib_table") || tagged(*tree, "fp_lib_table")))
            for (const auto& node : *tree) {
                if (!tagged(node, "lib") || child(node, "disabled")) continue;
                const std::string type = child_atom(node, "type");
                if (!type.empty() && lower(type) != "kicad") continue;
                const std::string name = child_atom(node, "name");
                const std::string uri = child_atom(node, "uri");
                if (!name.empty() && !uri.empty()) entries->emplace_back(name, uri);
            }
    }
    std::size_t bytes = sizeof(Table) + entries->capacity() * sizeof(Table::value_type);
    for (const auto& [name, uri] : *entries) bytes += name.capacity() + uri.capacity();
    table_cache.put(key, current, entries, bytes);
    return entries;
}

std::vector<Lib> collect_libraries(bool symbols) {
    const Install install = detect();
    const char* filename = symbols ? "sym-lib-table" : "fp-lib-table";
    fs::path global = config_dir() / filename;
    std::string scope = "user";
    if (!is_file(global)) {
        global = install.template_dir.empty() ? fs::path() : fs::u8path(install.template_dir) / filename;
        scope = "template";
    }
    std::map<std::string, Lib> merged;
    auto add_table = [&](const fs::path& path, const std::string& source) {
        const auto entries = table_entries(path);
        for (const auto& [nickname, raw_uri] : *entries) {
            std::string uri = expanded(raw_uri, install, source != "project");
            if (source == "project" && util::networkRefRefused(uri, path.parent_path())) continue;
            fs::path p = fs::u8path(uri);
            if (p.is_relative() && uri.find("${") == std::string::npos &&
                uri.find("$(") == std::string::npos) p = path.parent_path() / p;
            merged[nickname] = Lib{nickname, p.lexically_normal().u8string(), source};
        }
    };
    if (!global.empty()) add_table(global, scope);
    if (!project_dir.empty()) add_table(fs::u8path(project_dir) / filename, "project");
    std::vector<Lib> result;
    for (auto& [name, lib] : merged) result.push_back(std::move(lib));
    return result;
}

// Child properties override same-named parent properties; graphic units retain the
// parent's geometry but are renamed for the derived symbol before embedding.
json derive_symbol(json parent, const std::string& parent_name,
                   const json& derived, const std::string& name) {
    json result = json::array({"symbol", name});
    std::set<std::string> properties, singleton, units;
    for (std::size_t i = 2; i < derived.size(); ++i) {
        const auto& n = derived[i];
        const std::string tag = atom(n, 0);
        if (tag == "property") properties.insert(atom(n, 1));
        else if (tag == "symbol") {
            std::string unit = atom(n, 1);
            if (unit.rfind(name + "_", 0) == 0) unit.erase(0, name.size());
            units.insert(unit);
        } else if (!tag.empty() && tag != "extends") singleton.insert(tag);
    }
    for (std::size_t i = 2; i < parent.size(); ++i) {
        json& node = parent[i];
        const std::string tag = atom(node, 0);
        if (tag == "property" && properties.count(atom(node, 1))) continue;
        if (tag == "symbol") {
            std::string unit = atom(node, 1);
            if (unit.rfind(parent_name + "_", 0) == 0) unit.erase(0, parent_name.size());
            if (units.count(unit)) continue;
            if (!unit.empty() && unit[0] == '_') node[1] = name + unit;
        } else if (tag != "property" && singleton.count(tag)) continue;
        result.push_back(std::move(node));
    }
    for (std::size_t i = 2; i < derived.size(); ++i)
        if (!tagged(derived[i], "extends")) result.push_back(derived[i]);
    return result;
}

// A long or cyclic extends chain in an external file must not exhaust
// the call stack. Resolve the chain once, then apply overrides base first.
std::optional<json> flatten_symbol(const SymbolNodes& nodes, const std::string& name) {
    std::vector<const SymbolNodes::value_type*> chain;
    std::set<const SymbolNode*> visiting;
    std::string current = name;
    while (!current.empty()) {
        const auto it = nodes.find(current);
        // KiCad itself allows a single level of `extends`.
        if (it == nodes.end() || chain.size() >= 32 || !visiting.insert(&it->second).second)
            return std::nullopt;
        chain.push_back(&*it);
        current = child_atom(it->second.node, "extends");
    }
    if (chain.empty()) return std::nullopt;
    json result = chain.back()->second.node;
    for (auto i = chain.size() - 1; i > 0; --i)
        result = derive_symbol(std::move(result), chain[i]->first, chain[i - 1]->second.node,
                               chain[i - 1]->first);
    return result;
}

std::vector<std::string> words(const std::string& text) {
    std::vector<std::string> result;
    std::string word;
    for (char c : text) {
        if (std::isspace(static_cast<unsigned char>(c)) || c == ',') {
            if (!word.empty()) { result.push_back(word); word.clear(); }
        } else word += c;
    }
    if (!word.empty()) result.push_back(word);
    return result;
}
SymbolSummary symbol_summary(const json& node, const std::string& name) {
    std::string description = property(node, "Description");
    if (description.empty()) description = property(node, "ki_description");
    std::string keywords = property(node, "ki_keywords");
    if (keywords.empty()) keywords = property(node, "Keywords");
    int pins = 0;
    for (const auto& field : node)
        pins += tagged(field, "symbol") ? field.at(2).get<int>() : count_tag(field, "pin");
    return {name, std::move(description), words(keywords), property(node, "Reference"),
            static_cast<std::size_t>(pins), property(node, "Footprint"), child(node, "power") != nullptr};
}
std::shared_ptr<const SymbolFile> symbols_in_file(const std::string& path) {
    const Stamp current = stamp(fs::u8path(path));
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        if (auto cached = symbol_cache.get(path, current)) return cached;
    }
    auto file = std::make_shared<SymbolFile>();
    file->stamp = current;
    if (current.exists) {
        if (const auto nodes = parse_symbol_file(fs::u8path(path))) {
            file->symbols.reserve(nodes->size());
            file->ranges.reserve(nodes->size());
            for (const auto& [name, entry] : *nodes) {
                if (child(entry.node, "extends")) {
                    const auto flat = flatten_symbol(*nodes, name);
                    if (!flat) continue;
                    file->symbols.push_back(symbol_summary(*flat, name));
                } else file->symbols.push_back(symbol_summary(entry.node, name));
                file->ranges.push_back(entry.range);
            }
        }
    }
    const auto bytes = file->bytes();
    std::lock_guard<std::mutex> lock(cache_mutex);
    symbol_cache.put(path, current, file, bytes);
    return file;
}

// Resolve thread-local project overrides here, then read independent libraries
// without holding the cache lock. Visit immutable results in table order.
std::vector<Lib> search_libraries(bool symbols) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    return collect_libraries(symbols);
}
// Fetch complete geometry only for the requested symbol and its ancestors.
// Byte offsets belong to this exact file stamp. Check the selected name
// before using each slice and reject a file changed during the read.
std::optional<json> read_symbol(const std::string& path, const std::string& name) {
    const auto file = symbols_in_file(path);
    const auto& symbols = file->symbols;
    if (symbols.empty()) return std::nullopt;
    std::ifstream in(fs::u8path(path), std::ios::binary);
    if (!in) return std::nullopt;
    SymbolNodes nodes;
    std::string next = name;
    while (!next.empty()) {
        const auto it = std::lower_bound(symbols.begin(), symbols.end(), next,
            [](const SymbolSummary& s, const std::string& key) { return s.name < key; });
        if (it == symbols.end() || it->name != next || nodes.count(next)) return std::nullopt;
        const auto range = file->ranges[it - symbols.begin()];
        in.seekg(range.start);
        std::string text(range.length, '\0');
        if (!in.read(text.data(), static_cast<std::streamsize>(range.length))) return std::nullopt;
        json node;
        try { node = kicad::sexpr_parse(text); }
        catch (const std::exception&) { return std::nullopt; }
        if (!tagged(node, "symbol") || atom(node, 1) != next) return std::nullopt;
        std::string parent = child_atom(node, "extends");
        nodes.emplace(next, SymbolNode{std::move(node), range});
        next = std::move(parent);
    }
    if (!(stamp(fs::u8path(path)) == file->stamp)) return std::nullopt;
    return flatten_symbol(nodes, name);
}

std::shared_ptr<const FootprintInfo> footprint_info(const fs::directory_entry& file) {
    const std::string key = file.path().u8string();
    const Stamp current = stamp(file);
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        if (auto cached = footprint_cache.get(key, current)) return cached;
    }
    auto info = std::make_shared<FootprintInfo>();
    if (current.exists) {
        if (const auto text = read_file(file.path())) {
            try {
                const auto data = kicad::library_metadata(*text);
                if (tagged(data.node, "footprint")) {
                    info->description = child_atom(data.node, "descr");
                    info->tags = child_atom(data.node, "tags");
                    info->pads = static_cast<int>(data.pads);
                }
            } catch (const std::exception&) {
                // As with imports, malformed footprints are not searchable.
            }
        }
    }
    const auto bytes = sizeof(*info) + info->description.capacity() + info->tags.capacity();
    std::lock_guard<std::mutex> lock(cache_mutex);
    footprint_cache.put(key, current, info, bytes);
    return info;
}

std::pair<std::string, std::string> split_id(const std::string& id) {
    const auto colon = id.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 == id.size()) return {};
    return {id.substr(0, colon), id.substr(colon + 1)};
}
int score(const catalog_search::Lowercase& fold, const std::string& query,
          const std::string& id, const std::string& name,
          const std::string& keywords, const std::string& description) {
    if (query.empty()) return 1;
    const auto folded = fold(id);
    if (folded == query) return 500;
    if (fold(name) == query) return 450;
    if (folded.find(query) != std::string::npos) return 400;
    if (fold(keywords).find(query) != std::string::npos) return 200;
    return fold(description).find(query) != std::string::npos ? 100 : 0;
}
struct Hit { int score; std::string id; json entry; };
json ranked(std::vector<Hit>& hits, int limit) {
    catalog_search::rank(hits, limit, [](const Hit& a, const Hit& b) {
        return a.score != b.score ? a.score > b.score : a.id < b.id;
    });
    json result = json::array();
    for (auto& hit : hits) {
        result.push_back(std::move(hit.entry));
    }
    return result;
}
}  // namespace

Install detect() {
    static std::mutex mutex;
    static std::map<std::vector<std::string>, Install> cache;
    const std::vector<std::string> key = {env("CHUDWARE_KICAD_CLI"), env("CHUDWARE_KICAD_DIR"),
        env("PATH"), env("LOCALAPPDATA"), env("ProgramFiles"), env("ProgramFiles(x86)"),
        env("KICAD10_SYMBOL_DIR"), env("KICAD10_FOOTPRINT_DIR"), env("KICAD10_3DMODEL_DIR"), env("KICAD10_TEMPLATE_DIR")};
    std::lock_guard<std::mutex> lock(mutex);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    Install install = detect_uncached();
    if (install.cli.empty()) return install;  // setup may still be installing it
    if (cache.size() >= 8) cache.clear();
    return cache.emplace(key, std::move(install)).first->second;
}
void set_project_dir(const std::string& dir) {
    project_dir = dir.empty() ? std::string() : absolute_path(fs::u8path(dir));
}
std::optional<json> symbol_sexpr(const std::string& libid) {
    const auto [nickname, name] = split_id(libid);
    if (nickname.empty()) return std::nullopt;
    for (const auto& lib : search_libraries(true))
        if (lib.nickname == nickname) return read_symbol(lib.uri, name);
    return std::nullopt;
}
std::optional<json> footprint_sexpr(const std::string& fpid) {
    const auto [nickname, name] = split_id(fpid);
    if (nickname.empty() || name == "." || name == ".." ||
        name.find_first_of("/\\") != std::string::npos) return std::nullopt;
    for (const auto& lib : search_libraries(false)) if (lib.nickname == nickname) {
        auto tree = parse_file(fs::u8path(lib.uri) / fs::u8path(name + ".kicad_mod"));
        if (tree && tagged(*tree, "footprint")) return tree;
        return std::nullopt;
    }
    return std::nullopt;
}
std::vector<SymbolLibrary> symbol_libraries() {
    const auto libs = search_libraries(true);
    std::vector<SymbolLibrary> results(libs.size());
    pool::shared().parallel_for(static_cast<int>(libs.size()), [&](int i) {
        const auto file = symbols_in_file(libs[i].uri);
        results[i] = {libs[i].nickname,
                      std::shared_ptr<const std::vector<SymbolSummary>>(file, &file->symbols)};
    });
    return results;
}
json search_symbols(const std::string& query, int limit) {
    const catalog_search::Lowercase fold;
    const std::string needle = fold(trim(query));
    std::vector<Hit> hits;
    for (const auto& lib : symbol_libraries()) {
        for (const auto& item : *lib.symbols) {
            const std::string id = lib.nickname + ":" + item.name;
            std::string keywords;
            for (const auto& word : item.keywords) keywords += word + " ";
            const int ranking = score(fold, needle, id, item.name, keywords, item.description);
            if (!ranking) continue;
            hits.push_back({ranking, id, json{{"libid", id}, {"description", item.description},
                {"keywords", item.keywords}, {"pin_count", item.pin_count}, {"footprint", item.footprint}}});
        }
    }
    return ranked(hits, limit);
}
json symbol_catalog() {
    json result = json::array();
    for (const auto& lib : symbol_libraries()) {
        for (const auto& item : *lib.symbols)
            result.push_back({{"libid", lib.nickname + ":" + item.name}, {"name", item.name},
                              {"description", item.description}, {"keywords", item.keywords},
                              {"pin_count", item.pin_count}, {"footprint", item.footprint},
                              {"prefix", item.prefix}, {"power", item.power}});
    }
    return result;
}
std::vector<FootprintMatch> footprint_matches(const std::string& query) {
    const catalog_search::Lowercase fold;
    const std::string needle = fold(trim(query));
    const auto libs = search_libraries(false);
    std::vector<std::vector<FootprintMatch>> results(libs.size());
    pool::shared().parallel_for(static_cast<int>(libs.size()), [&](int i) {
        const auto& lib = libs[i];
        std::error_code ec;
        for (fs::directory_iterator it(fs::u8path(lib.uri), ec), end; !ec && it != end; it.increment(ec)) {
            const auto& path = it->path();
            if (path.extension() != ".kicad_mod" || !it->is_regular_file(ec)) continue;
            const auto info = footprint_info(*it);
            if (info->pads < 0) continue;
            const std::string name = path.stem().u8string();
            std::string id = lib.nickname + ":" + name;
            const int ranking = score(fold, needle, id, name, info->tags, info->description);
            if (!ranking) continue;
            results[i].push_back({ranking, std::move(id), info->description,
                                  static_cast<std::size_t>(info->pads)});
        }
    });
    std::size_t count = 0;
    for (const auto& group : results) count += group.size();
    std::vector<FootprintMatch> hits;
    hits.reserve(count);
    for (auto& group : results)
        for (auto& hit : group) hits.push_back(std::move(hit));
    return hits;
}

json ranked_footprints(std::vector<FootprintMatch>& hits, int limit) {
    catalog_search::rank(hits, limit, [](const FootprintMatch& a, const FootprintMatch& b) {
        return a.score != b.score ? a.score > b.score : a.id < b.id;
    });
    json result = json::array();
    for (const auto& hit : hits)
        result.push_back({{"fpid", hit.id}, {"description", hit.description}, {"pad_count", hit.pads}});
    return result;
}

json search_footprints(const std::string& query, int limit) {
    auto hits = footprint_matches(query);
    return ranked_footprints(hits, limit);
}
json libraries() {
    std::lock_guard<std::mutex> lock(cache_mutex);
    json result{{"symbol", json::array()}, {"footprint", json::array()}};
    for (const auto& lib : collect_libraries(true))
        result["symbol"].push_back({{"nickname", lib.nickname}, {"uri", lib.uri}, {"scope", lib.scope}});
    for (const auto& lib : collect_libraries(false))
        result["footprint"].push_back({{"nickname", lib.nickname}, {"uri", lib.uri}, {"scope", lib.scope}});
    return result;
}
}  // namespace chudware::ecad::kicad_libs
