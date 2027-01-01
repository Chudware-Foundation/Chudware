#pragma once

// Chats that can stay in their session files.
//
// A session file that holds exactly what the app would write for that chat does not need its
// messages in memory as well: the Sessions list shows a handful of values, and opening the chat
// reads the file. These records name such files. They are also kept in a small cache between
// launches, so a start only parses the session files that changed since. A record counts only
// while its file has the same size and time; without the cache every file is parsed, as before.
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>

namespace ui::chat_persistence {

struct FileStamp {
    uint64_t bytes = 0;
    int64_t modified = 0;   // the clock of std::filesystem, compared only with itself
    bool operator==(const FileStamp& o) const { return bytes == o.bytes && modified == o.modified; }
    bool operator!=(const FileStamp& o) const { return !(*this == o); }
    bool read(const std::string& path) {
        std::error_code ec;
        bytes = std::filesystem::file_size(path, ec);
        if (ec) return false;
        const auto time = std::filesystem::last_write_time(path, ec);
        modified = ec ? 0 : static_cast<int64_t>(time.time_since_epoch().count());
        return !ec;
    }
};

struct SavedSession {
    FileStamp file;
    nlohmann::json metadata;      // the file without its "msgs" and "agent_dag"
    size_t messages = 0;
    double lastTs = 0.0;          // time of the last message
    double lastActivity = 0.0;    // newest time any message carries
    // A chat without a project: the project root that none of its files lie under. The search for
    // one has to read the messages again when another root is open.
    std::string foreignRoot;
    uint64_t dagRevision = 0;     // agent trace as read from the file; not cached
};
using SavedSessions = std::map<std::string, SavedSession>;   // by chat id

constexpr int kSavedSessionsVersion = 1;

// `build` is the app version: another one may write the same chat differently.
inline nlohmann::json savedSessionsToJson(const SavedSessions& sessions, const std::string& directory,
                                          const std::string& build) {
    nlohmann::json list = nlohmann::json::object();
    for (const auto& [id, s] : sessions)
        list[id] = {{"bytes", s.file.bytes}, {"modified", s.file.modified}, {"meta", s.metadata},
                    {"messages", s.messages}, {"last_ts", s.lastTs},
                    {"last_activity", s.lastActivity}, {"foreign_root", s.foreignRoot}};
    return {{"version", kSavedSessionsVersion}, {"build", build}, {"directory", directory},
            {"sessions", std::move(list)}};
}

// Empty for another folder, app version or format, and for anything malformed.
inline SavedSessions savedSessionsFromJson(const nlohmann::json& root, const std::string& directory,
                                           const std::string& build) {
    SavedSessions out;
    try {
        if (root.at("version") != kSavedSessionsVersion || root.at("build") != build ||
            root.at("directory") != directory) return {};
        for (const auto& [id, j] : root.at("sessions").items()) {
            SavedSession s;
            s.file.bytes = j.at("bytes").get<uint64_t>();
            s.file.modified = j.at("modified").get<int64_t>();
            s.metadata = j.at("meta");
            s.messages = j.at("messages").get<size_t>();
            s.lastTs = j.at("last_ts").get<double>();
            s.lastActivity = j.at("last_activity").get<double>();
            s.foreignRoot = j.at("foreign_root").get<std::string>();
            if (!s.metadata.is_object() || s.metadata.value("id", std::string()) != id) return {};
            out.emplace(id, std::move(s));
        }
    } catch (const nlohmann::json::exception&) {
        return {};
    }
    return out;
}

}  // namespace ui::chat_persistence
