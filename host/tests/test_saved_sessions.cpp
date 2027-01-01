// The records that let a chat stay in its session file (src/ui/copilot/saved_sessions.h), and a
// save that leaves such a file alone. A record believed wrongly would show an old chat; a kept
// file removed by a save would lose one.
#include "ui/copilot/saved_sessions.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// conversations.cpp defines these two above its include of the writer.
namespace ui {
static bool fsyncPath(const std::string&, bool) { return true; }
static bool atomicWriteFileDurableImpl(const std::string& path, const std::string& data,
                                       bool* replaced) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << data;
    out.close();
    if (replaced) *replaced = (bool)out;
    return (bool)out;
}
}  // namespace ui
#include "ui/copilot/chat_persistence.h"

using namespace ui::chat_persistence;
namespace fs = std::filesystem;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (ok) return;
    std::cerr << "FAIL: " << what << "\n";
    ++failures;
}

static std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

int main() {
    const fs::path dir = fs::temp_directory_path() /
        ("chudware_saved_sessions_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    const auto file = (dir / "c1.json").string();
    std::ofstream(file) << "one";

    SavedSession s;
    check(s.file.read(file) && s.file.bytes == 3, "an existing file has a stamp");
    check(!FileStamp{}.read((dir / "none.json").string()), "a missing file has none");
    s.metadata = {{"id", "c1"}, {"title", "Bracket"}, {"queued_prompts", {"next"}}};
    s.messages = 7;
    s.lastTs = 1735689600.123456;
    s.lastActivity = 1735689601.5;
    s.foreignRoot = "/work";

    const auto saved = savedSessionsToJson({{"c1", s}}, "/chats", "1.0").dump();
    const auto root = nlohmann::json::parse(saved);
    const auto back = savedSessionsFromJson(root, "/chats", "1.0");
    check(back.size() == 1 && back.at("c1").file == s.file && back.at("c1").metadata == s.metadata &&
              back.at("c1").messages == 7 && back.at("c1").lastTs == s.lastTs &&
              back.at("c1").lastActivity == s.lastActivity && back.at("c1").foreignRoot == "/work",
          "a record survives the cache unchanged");
    check(savedSessionsFromJson(root, "/other", "1.0").empty(), "another folder's records are not used");
    check(savedSessionsFromJson(root, "/chats", "1.1").empty(), "another version's records are not used");
    auto broken = root;
    broken["sessions"]["c1"].erase("messages");
    check(savedSessionsFromJson(broken, "/chats", "1.0").empty(), "a damaged cache is not used");
    check(savedSessionsFromJson(nlohmann::json(nlohmann::json::value_t::discarded), "/chats", "1.0").empty(),
          "an unreadable cache is not used");

    std::ofstream(file) << "three";
    FileStamp now;
    check(now.read(file) && now != s.file, "a changed file has another stamp");

    // Two chats are kept, one is submitted; a third was deleted.
    std::ofstream((dir / "c2.json").string()) << "two";
    std::ofstream((dir / "c3.json").string()) << "gone";
    {
        Writer writer;
        Snapshot snapshot;
        snapshot.history = true;
        snapshot.directory = dir.string();
        snapshot.indexPath = (dir / "index.json").string();
        snapshot.keep = {"c1", "c2"};
        snapshot.owned = {"c1", "c2", "c3"};
        snapshot.files[dir.string() + "/c2.json"] = std::make_shared<const std::string>("two, changed");
        writer.submit(snapshot);
        check(writer.flush(), "the save succeeds");
        check(read(file) == "three", "a kept chat that was not submitted is left alone");
        check(read(dir / "c2.json") == "two, changed", "a submitted chat is written");
        check(!fs::exists(dir / "c3.json"), "a deleted chat is removed");
        // Another program wrote the file since; the next submission must still replace it.
        std::ofstream(file) << "elsewhere";
        snapshot.files[dir.string() + "/c1.json"] = std::make_shared<const std::string>("three");
        writer.submit(snapshot);
        check(writer.flush() && read(file) == "three", "a chat taken up again is compared with its file");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (!failures) std::cout << "saved sessions: ok\n";
    return failures ? 1 : 0;
}
