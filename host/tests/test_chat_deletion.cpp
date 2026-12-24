// Deleting a chat must reach the disk (src/ui/copilot/chat_persistence.h): the index stops
// naming it, its files and its agent transcript go, and trouble with one chat never keeps
// another chat's deletion from being saved. A chat still on disk comes back at the next start.
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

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

static int failures = 0;
static void check(bool ok, const char* what) {
    if (ok) return;
    std::cerr << "FAIL: " << what << "\n";
    ++failures;
}
static Bytes bytes(const std::string& text) { return std::make_shared<const std::string>(text); }
static void put(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
static std::string get(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

struct Store {
    fs::path dir;
    explicit Store(const char* name)
        : dir(fs::temp_directory_path() / ("chudware_chat_deletion_" + std::string(name))) {
        fs::remove_all(dir);
        fs::create_directories(dir);
    }
    ~Store() { std::error_code ec; fs::remove_all(dir, ec); }
    // One save with exactly these chats resident, as snapshotChatHistory submits it.
    Snapshot save(const std::set<std::string>& ids) const {
        Snapshot s;
        s.history = true;
        s.directory = dir.string();
        s.indexPath = (dir / "index.json").string();
        std::string order;
        for (const auto& id : ids) {
            s.files[(dir / (id + ".json")).string()] = bytes("chat " + id);
            s.keep.insert(id);
            order += id + " ";
        }
        s.files[s.indexPath] = bytes(order);
        return s;
    }
    bool has(const std::string& name) const { return fs::exists(dir / name); }
};

static const char* kTranscript = "2026-01-02T03-04-05-678Z_01a2a4cf-7e2b-724f-823e-93c911353ef3";

static void testDeleteOneThenSeveral() {
    Store store("several");
    Writer writer;
    writer.submit(store.save({"c1", "c2", "c3", "c4"}));
    check(writer.flush() && store.has("c4.json"), "chats are saved");
    put(store.dir / "c2.raw.jsonl", "{}\n");
    writer.submit(store.save({"c1", "c3", "c4"}));
    check(writer.flush(), "one deletion is saved");
    check(!store.has("c2.json") && !store.has("c2.raw.jsonl"), "the deleted chat's files are gone");
    writer.submit(store.save({"c1"}));
    writer.submit(store.save({}));
    check(writer.flush() && !store.has("c1.json") && !store.has("c3.json") && !store.has("c4.json"),
          "several deletions in a row leave nothing");
    check(get(store.dir / "index.json").empty(), "the index names no chat");
}

static void testAgentTranscriptGoesWithItsFolder() {
    Store store("transcript");
    const std::string t = kTranscript;
    put(store.dir / (t + ".jsonl"), "{}\n");
    put(store.dir / t / "0-Sub.jsonl", "{}\n");
    put(store.dir / "other.jsonl", "{}\n");
    put(store.dir / ".external-runs" / (t + ".jsonl"), "");
    Writer writer;
    Snapshot s = store.save({"c1"});
    s.removeFiles = {t + ".jsonl"};
    writer.submit(std::move(s));
    check(writer.flush() && !store.has(t + ".jsonl") && !store.has(t),
          "the transcript and its subagent folder are removed");
    check(store.has("other.jsonl") && store.has(".external-runs/" + t + ".jsonl"),
          "nothing else is removed");
}

static void testOneBadChatDoesNotBlockDeletion() {
    Store store("bad");
    Writer writer;
    writer.submit(store.save({"bad", "c1", "c2"}));
    check(writer.flush(), "chats are saved");
    Snapshot s = store.save({"bad", "c2"});
    const std::string bad = (store.dir / "bad.json").string();
    s.files.erase(bad);
    s.serialized[bad] = []() -> Bytes { throw std::runtime_error("invalid UTF-8"); };
    writer.submit(std::move(s));
    check(!writer.flush() && !writer.takeError().empty(), "the failing chat is reported");
    check(!store.has("c1.json"), "the deleted chat is removed all the same");
    check(get(store.dir / "index.json") == "bad c2 ", "the index is saved all the same");
    check(get(bad) == "chat bad", "the failing chat keeps its last good file");
    writer.submit(store.save({"bad", "c2"}));
    check(writer.flush(), "the next good save clears the failure");
}

static void testOpenRawLogIsClosedFirst() {
    Store store("raw");
    Writer writer;
    writer.submit(store.save({"c1"}));
    writer.flush();
    const std::string raw = (store.dir / "c1.raw.jsonl").string();
    std::FILE* open = std::fopen(raw.c_str(), "ab");
    Snapshot s = store.save({});
    s.closeRaw = [&](const std::string& path) {
        if (open && fs::path(path) == fs::path(raw)) { std::fclose(open); open = nullptr; }
    };
    writer.submit(std::move(s));
    writer.flush();
    check(!open && !store.has("c1.raw.jsonl"), "the raw log this process still had open is removed");
    if (open) std::fclose(open);
}

#ifdef _WIN32
// Another program can hold a file open. The other deletions must still happen, and this one must
// succeed once the file is free.
static void testLockedFileIsRetried() {
    Store store("locked");
    Writer writer;
    writer.submit(store.save({"c1", "c2"}));
    writer.flush();
    HANDLE lock = CreateFileA((store.dir / "c1.json").string().c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    writer.submit(store.save({}));
    check(!writer.flush() && store.has("c1.json") && !store.has("c2.json"),
          "a locked chat does not keep the next one");
    check(get(store.dir / "index.json").empty(), "the index is saved before the removals");
    CloseHandle(lock);
    check(writer.flush() && !store.has("c1.json"), "the removal succeeds once the file is free");
}
#endif

int main() {
    testDeleteOneThenSeveral();
    testAgentTranscriptGoesWithItsFolder();
    testOneBadChatDoesNotBlockDeletion();
    testOpenRawLogIsClosedFirst();
#ifdef _WIN32
    testLockedFileIsRetried();
#endif
    if (!failures) std::cout << "test_chat_deletion: all tests passed\n";
    return failures ? 1 : 0;
}
