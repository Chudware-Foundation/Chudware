// File references stay valid across machines and operating systems (contracts/doc_ops.md §45).
//
// A project saved on Windows ("..\Parts\Block.step+", "C:\Users\...") must open on Linux and
// macOS and the other way round, after the project folder is copied, renamed or moved, and
// after an assembly moves within its project. Every save writes the portable spelling back.
#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <cwctype>

#include "doc/drawing_session.h"
#include "doc/session.h"
#include "doc/stepplus.h"
#include "util/platform_paths.h"
#include "util/portable_ref.h"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

using nlohmann::json;
namespace fs = std::filesystem;
namespace doc = chudware::doc;
using chudware::util::StoredRef;

namespace {

struct TempRoot {
    fs::path dir;
    std::vector<std::string> docs;
    explicit TempRoot(const std::string& name)
        : dir(fs::temp_directory_path() / ("chudware-portable-" + name)) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir);
    }
    ~TempRoot() {
        for (const auto& id : docs) try { doc::doc_close(id); } catch (...) {}
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string keep(const std::string& id) { docs.push_back(id); return id; }
    void close(const std::string& id) {
        doc::doc_close(id);
        docs.erase(std::remove(docs.begin(), docs.end(), id), docs.end());
    }
};

void touch(const fs::path& p) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << "x";
}

void mark_project(const fs::path& root) {
    fs::create_directories(root / ".plm");
    std::ofstream(root / ".plm" / "manifest.json") << R"({"schema":"aicad.plm/1","items":[]})";
}

std::string make_block(TempRoot& t, const fs::path& path) {
    const std::string part = t.keep(doc::doc_new("part", "Block").at("doc_id"));
    doc::doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    fs::create_directories(path.parent_path());
    doc::doc_save(part, path.string());
    return part;
}

std::string make_assembly(TempRoot& t, const fs::path& part_path, const fs::path& path,
                          const std::string& project_dir = {}) {
    const std::string assembly =
        t.keep(doc::doc_new("assembly", "Top", false, project_dir).at("doc_id"));
    doc::doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}}
    }), false);
    fs::create_directories(path.parent_path());
    doc::doc_save(assembly, path.string());
    return assembly;
}

json stored_source(const fs::path& assembly) {
    return doc::stepplus_open(assembly.string()).doc.at("components")[0].at("source");
}

// Rewrite the stored reference the way another machine or OS would have saved it.
void store_reference(const fs::path& assembly, const std::string& path) {
    auto stored = doc::stepplus_open(assembly.string());
    stored.doc["components"][0]["source"]["path"] = path;
    doc::stepplus_save(stored.doc, assembly.string(), stored.extra);
}

std::size_t bodies_after_open(TempRoot& t, const fs::path& assembly) {
    const std::string id = t.keep(doc::doc_open(assembly.string()).at("doc_id"));
    const auto n = doc::doc_asm_world_bodies(id).at("bodies").size();
    t.close(id);
    return n;
}

}  // namespace

TEST_CASE("a network path is recognised in any spelling") {
    using chudware::util::networkShare;
    for (const char* text : {"\\\\Server\\Share\\a.step+", "//server/share/a.step+", "\\/server/Share\\a",
                             "/\\server\\share", "\\\\?\\UNC\\server\\share\\a", "//?/unc/server/share/a",
                             "\\??\\UNC\\server\\share\\a"})
        CHECK_MESSAGE(networkShare(text) == "server/share", text);
    for (const char* text : {"\\\\?\\C:\\a", "\\\\.\\pipe\\a", "//./a", "\\??\\C:\\a", "\\\\?"})
        CHECK_MESSAGE(networkShare(text) == "?", text);
    CHECK(networkShare("\\\\server") == "server/");
    for (const char* text : {"", "/", "a\\\\b", "..\\a", "/home/me/a", "C:\\a", "C://a", "./x//y"})
        CHECK_MESSAGE(networkShare(text).empty(), text);
}

TEST_CASE("a file cannot name another computer, except the share it is on itself") {
    using chudware::util::networkRefRefused;
    using chudware::util::resolveStoredRef;
    TempRoot t("network-refs");
    const fs::path& local = t.dir;
    const fs::path share = fs::u8path("\\\\nas\\Projects\\pump");
    for (const char* text : {"\\\\other\\s\\a.step+", "//other/s/a.step+", "\\/other\\s/a.step+",
                             "\\\\?\\UNC\\other\\s\\a.step+", "\\\\.\\pipe\\a", "\\\\?\\C:\\a.step+"}) {
        CHECK_MESSAGE(networkRefRefused(text, local), text);
        CHECK_MESSAGE(networkRefRefused(text, share), text);
        const auto r = resolveStoredRef(text, local);
        CHECK_FALSE(r.found);
        CHECK(r.path.empty());
        CHECK(std::string(r.how) == "network");
    }
    CHECK(networkRefRefused("\\\\nas\\projects\\parts\\a.step+", local));
    CHECK(networkRefRefused("\\\\nas\\projects\\parts\\a.step+", {}));
    CHECK_FALSE(networkRefRefused("\\\\NAS\\projects\\parts\\a.step+", share));
    CHECK_FALSE(networkRefRefused("//nas/projects/parts/a.step+", share));
    CHECK_FALSE(networkRefRefused("..\\parts\\a.step+", share));
    CHECK_FALSE(networkRefRefused("C:\\parts\\a.step+", local));
    // A share the user opened a file from may be referred to by the files they open next.
    chudware::util::allowNetworkShareOf("\\\\library\\Bolts\\m6.step+");
    CHECK_FALSE(networkRefRefused("//library/bolts/m8.step+", local));
    CHECK(networkRefRefused("//library/other/m8.step+", local));
    chudware::util::allowNetworkShareOf("\\\\.\\pipe\\a");
    CHECK(networkRefRefused("\\\\.\\pipe\\a", local));
}

TEST_CASE("a refused network reference still finds the moved project beside the document") {
    TempRoot t("refused-share");
    touch(t.dir / "parts" / "block.step+");
    const auto r = chudware::util::resolveStoredRef("\\\\other\\s\\proj\\parts\\block.step+", t.dir);
    CHECK(r.found);
    CHECK(std::string(r.how) == "moved");
    CHECK(fs::equivalent(r.path, t.dir / "parts" / "block.step+"));
}

TEST_CASE("an assembly refuses a component on a share it is not on") {
    TempRoot t("refused-component");
    make_block(t, t.dir / "block.step+");
    make_assembly(t, t.dir / "block.step+", t.dir / "top.step+");
    store_reference(t.dir / "top.step+", "\\\\chudware-refused.invalid\\s\\other.step+");
    CHECK(bodies_after_open(t, t.dir / "top.step+") == 0);
    CHECK(stored_source(t.dir / "top.step+").at("path") == "\\\\chudware-refused.invalid\\s\\other.step+");
}

TEST_CASE("stored references parse the same whichever OS wrote them") {
    auto r = chudware::util::parseStoredRef("..\\Parts\\Block.step+");
    CHECK(r.kind == StoredRef::Kind::Relative);
    CHECK(r.parts == std::vector<std::string>{"..", "Parts", "Block.step+"});
    r = chudware::util::parseStoredRef("../parts//./block.step+");
    CHECK(r.parts == std::vector<std::string>{"..", "parts", "block.step+"});
    r = chudware::util::parseStoredRef("c:\\Users\\Me\\proj\\a.step+");
    CHECK(r.kind == StoredRef::Kind::Drive);
    CHECK(r.root == "C:");
    CHECK(r.parts.size() == 4);
    r = chudware::util::parseStoredRef("D:/work/a.step+");
    CHECK(r.kind == StoredRef::Kind::Drive);
    CHECK(r.root == "D:");
    r = chudware::util::parseStoredRef("\\\\server\\share\\proj\\a.step+");
    CHECK(r.kind == StoredRef::Kind::Unc);
    CHECK(r.root == "server/share");
    CHECK(r.parts == std::vector<std::string>{"proj", "a.step+"});
    r = chudware::util::parseStoredRef("/home/me/proj/a.step+");
    CHECK(r.kind == StoredRef::Kind::RootedNoDrive);
    // A drive-relative path names no fixed folder on any OS.
    r = chudware::util::parseStoredRef("c:parts\\a.step+");
    CHECK(r.kind == StoredRef::Kind::DriveRelative);
    CHECK(r.root == "C:");
    CHECK(r.parts == std::vector<std::string>{"parts", "a.step+"});
    CHECK(chudware::util::parseStoredRef("C:").kind == StoredRef::Kind::DriveRelative);
    CHECK(chudware::util::resolveStoredRef("C:a.step+", fs::temp_directory_path()).path.empty());
    CHECK(chudware::util::parseStoredRef("").kind == StoredRef::Kind::Empty);
    CHECK(chudware::util::parseStoredRef("./").kind == StoredRef::Kind::Empty);
}

TEST_CASE("references are written relative with forward slashes") {
#if defined(_WIN32)
    const fs::path base = "C:\\work\\proj\\asm";
    CHECK(chudware::util::portableRef("C:\\work\\proj\\parts\\a.step+", base) == "../parts/a.step+");
    CHECK(chudware::util::portableRef("D:\\other\\a.step+", base) == "D:/other/a.step+");
    CHECK(chudware::util::projectRef("C:\\work\\proj\\parts\\a.step+", "C:\\work\\proj") ==
          "parts/a.step+");
    // Windows folder names match whatever their letter case: a drive letter or folder typed
    // in another case is still the same folder, so the reference stays relative.
    CHECK(chudware::util::portableRef("c:\\work\\proj\\parts\\a.step+", base) == "../parts/a.step+");
    CHECK(chudware::util::portableRef("C:\\Work\\PROJ\\asm\\sub\\a.step+", base) == "sub/a.step+");
    CHECK(chudware::util::projectRef("c:\\work\\proj\\parts\\a.step+", "C:\\Work\\Proj") ==
          "parts/a.step+");
    CHECK(chudware::util::projectClimb("c:\\work\\proj\\asm\\sub", "C:\\WORK\\proj") == "../..");
    CHECK(chudware::util::projectClimb("C:\\work\\proj", "c:\\work\\proj") == ".");
    CHECK(chudware::util::projectClimb("D:\\work\\proj", "C:\\work\\proj").empty());
#else
    const fs::path base = "/work/proj/asm";
    CHECK(chudware::util::portableRef("/work/proj/parts/a.step+", base) == "../parts/a.step+");
    CHECK(chudware::util::portableRef("/work/proj/asm/sub/a.step+", base) == "sub/a.step+");
    // Only the filesystem root in common: the absolute path says more.
    CHECK(chudware::util::portableRef("/other/a.step+", base) == "/other/a.step+");
    CHECK(chudware::util::projectRef("/work/proj/parts/a.step+", "/work/proj") == "parts/a.step+");
    CHECK(chudware::util::projectRef("/elsewhere/a.step+", "/work/proj").empty());
    CHECK(chudware::util::projectClimb("/work/proj/asm/sub", "/work/proj") == "../..");
    CHECK(chudware::util::projectClimb("/work/proj", "/work/proj") == ".");
    CHECK(chudware::util::projectClimb("/elsewhere", "/work/proj").empty());
#endif
}

TEST_CASE("a missing reference is found by spelling, case, project folder and move") {
    TempRoot t("resolve");
    const auto proj = t.dir / "Proj";
    touch(proj / "parts" / "block.step+");
    fs::create_directories(proj / "asm" / "deep");
    const auto want = proj / "parts" / "block.step+";
    const auto base = proj / "asm";
    auto same = [](const fs::path& a, const fs::path& b) {
        return fs::weakly_canonical(a) == fs::weakly_canonical(b);
    };

    auto r = chudware::util::resolveStoredRef("../parts/block.step+", base);
    CHECK(r.found);
    CHECK(std::string(r.how) == "exact");
    r = chudware::util::resolveStoredRef("..\\parts\\block.step+", base);
    CHECK(r.found);
    CHECK(same(r.path, want));
    r = chudware::util::resolveStoredRef("..\\PARTS\\Block.STEP+", base);
    CHECK(r.found);
    CHECK(same(r.path, want));
    // The assembly moved deeper; its folder-relative path is stale, the project path is not.
    r = chudware::util::resolveStoredRef("../parts/block.step+", base / "deep", "parts/block.step+", proj);
    CHECK(r.found);
    CHECK(std::string(r.how) == "project");
    CHECK(same(r.path, want));
    // Another machine's absolute path, on either OS.
    for (const char* other : {"C:\\Users\\Someone\\Desktop\\PROJ\\parts\\block.step+",
                              "/home/someone/proj/parts/block.step+",
                              "\\\\nas\\cad\\proj\\parts\\block.step+"}) {
        r = chudware::util::resolveStoredRef(other, base);
        CHECK_MESSAGE(r.found, other);
        CHECK_MESSAGE(same(r.path, want), other);
    }
    // A bare name is never matched in a parent folder.
    touch(t.dir / "lonely.step+");
    CHECK_FALSE(chudware::util::resolveStoredRef("/x/lonely.step+", base).found);
    CHECK_FALSE(chudware::util::resolveStoredRef("missing/nothing.step+", base).found);
}

TEST_CASE("a letter-case match is taken only when it is the only one") {
    TempRoot t("case");
    touch(t.dir / "parts" / "bolt.step+");
    std::error_code ec;
    // A case-insensitive disk (Windows, macOS) cannot hold both spellings: nothing to test.
    if (fs::exists(t.dir / "parts" / "BOLT.step+", ec)) return;
    CHECK(chudware::util::resolveStoredRef("Parts/Bolt.step+", t.dir).found);
    touch(t.dir / "parts" / "Bolt.STEP+");
    CHECK_FALSE(chudware::util::resolveStoredRef("parts/BOLT.step+", t.dir).found);
}

#if defined(_WIN32)
TEST_CASE("a path is written in the disk's letter case on Windows") {
    TempRoot t("spelling");
    touch(t.dir / "Parts" / "Bolt.step+");
    const auto typed = t.dir / "PARTS" / "bolt.STEP+";
    const auto spelled = chudware::platform::onDiskSpelling(typed);
    CHECK(spelled.filename() == fs::path("Bolt.step+"));
    CHECK(spelled.parent_path().filename() == fs::path("Parts"));
    // The first missing part and what follows keep the spelling they were given.
    const auto missing = chudware::platform::onDiskSpelling(t.dir / "parts" / "New" / "Nut.step+");
    CHECK(missing.parent_path().filename() == fs::path("New"));
    CHECK(missing.parent_path().parent_path().filename() == fs::path("Parts"));
    std::wstring lower = typed.native();
    lower[0] = static_cast<wchar_t>(std::towlower(lower[0]));
    CHECK(chudware::platform::onDiskSpelling(fs::path(lower)).native()[0] == spelled.native()[0]);
    CHECK(std::iswupper(spelled.native()[0]));
}

TEST_CASE("a file is replaced while another process holds it or its folder open") {
    // Each of these refused every settings save for as long as the handle stayed open.
    TempRoot t("replace");
    const auto target = t.dir / "config.json", staged = t.dir / "config.json.tmp";
    const auto write = [](const fs::path& path, const char* text) {
        std::ofstream(path, std::ios::trunc) << text;
    };
    const auto replacedWhileHeld = [&](const fs::path& held, DWORD access, DWORD share) {
        write(target, "old");
        write(staged, "new");
        const HANDLE handle = ::CreateFileW(held.c_str(), access, share, nullptr, OPEN_EXISTING,
                                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        REQUIRE(handle != INVALID_HANDLE_VALUE);
        std::error_code plain, ec;
        fs::rename(staged, target, plain);
        CHECK(plain);  // the plain rename is what fails
        const bool replaced = chudware::platform::replaceFile(staged, target, ec);
        ::CloseHandle(handle);
        std::string text;
        std::ifstream(target) >> text;
        return replaced && !ec && text == "new" && !fs::exists(staged);
    };
    const DWORD all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    CHECK(replacedWhileHeld(t.dir, FILE_LIST_DIRECTORY, FILE_SHARE_READ));
    CHECK(replacedWhileHeld(t.dir, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_DELETE));
    CHECK(replacedWhileHeld(target, FILE_READ_ATTRIBUTES, all));
    CHECK(replacedWhileHeld(target, GENERIC_READ, all));
}
#endif

TEST_CASE("an assembly saved in a project stores folder- and project-relative paths") {
    TempRoot t("save");
    const auto proj = t.dir / "proj";
    mark_project(proj);
    make_block(t, proj / "parts" / "block.step+");
    const auto top = proj / "asm" / "top.step+";
    make_assembly(t, proj / "parts" / "block.step+", top);
    const json source = stored_source(top);
    CHECK(source.at("path") == "../parts/block.step+");
    CHECK(source.at("project_path") == "parts/block.step+");
    CHECK(doc::stepplus_open(top.string()).doc.at("project_root") == "..");
}

TEST_CASE("the project folder the app passes is used without a PLM project") {
    TempRoot t("given");
    const auto proj = t.dir / "proj";
    make_block(t, proj / "lib" / "block.step+");
    const auto top = proj / "work" / "cell" / "top.step+";
    make_assembly(t, proj / "lib" / "block.step+", top, proj.string());
    const json stored = doc::stepplus_open(top.string()).doc;
    CHECK(stored.at("components")[0].at("source").at("project_path") == "lib/block.step+");
    CHECK(stored.at("project_root") == "../..");
}

TEST_CASE("an assembly saved on Windows opens on any OS and is saved back portable") {
    TempRoot t("windows");
    const auto proj = t.dir / "proj";
    make_block(t, proj / "parts" / "block.step+");
    const auto top = proj / "asm" / "top.step+";
    const std::string assembly = make_assembly(t, proj / "parts" / "block.step+", top);
    t.close(assembly);

    SUBCASE("backslash relative path") {
        store_reference(top, "..\\parts\\block.step+");
        CHECK(bodies_after_open(t, top) == 1);
    }
    SUBCASE("backslashes and another letter case") {
        store_reference(top, "..\\Parts\\BLOCK.step+");
        CHECK(bodies_after_open(t, top) == 1);
    }
    SUBCASE("another computer's drive path") {
        store_reference(top, "C:\\Users\\Someone\\OneDrive\\proj\\parts\\block.step+");
        CHECK(bodies_after_open(t, top) == 1);
    }
    SUBCASE("a network share path") {
        store_reference(top, "\\\\nas\\cad\\proj\\parts\\block.step+");
        CHECK(bodies_after_open(t, top) == 1);
    }
    SUBCASE("a Linux or macOS absolute path") {
        store_reference(top, "/Users/someone/proj/parts/block.step+");
        CHECK(bodies_after_open(t, top) == 1);
    }
    const std::string reopened = t.keep(doc::doc_open(top.string()).at("doc_id"));
    doc::doc_save(reopened, top.string());
    CHECK(stored_source(top).at("path") == "../parts/block.step+");
}

TEST_CASE("an assembly moved within its project finds its parts from the project folder") {
    TempRoot t("moved-within");
    const auto proj = t.dir / "proj";
    mark_project(proj);
    make_block(t, proj / "parts" / "block.step+");
    const auto top = proj / "asm" / "top.step+";
    t.close(make_assembly(t, proj / "parts" / "block.step+", top));
    const auto moved = proj / "archive" / "2026" / "top.step+";
    fs::create_directories(moved.parent_path());
    fs::rename(top, moved);
    CHECK(bodies_after_open(t, moved) == 1);
    const std::string id = t.keep(doc::doc_open(moved.string()).at("doc_id"));
    doc::doc_save(id, moved.string());
    const json stored = doc::stepplus_open(moved.string()).doc;
    CHECK(stored.at("components")[0].at("source").at("path") == "../../parts/block.step+");
    CHECK(stored.at("project_root") == "../..");
}

#if defined(_WIN32)
TEST_CASE("a project opened by its short Windows name stores the same references") {
    TempRoot t("short name");
    const auto proj = t.dir / "Long Project Folder";
    mark_project(proj);
    std::wstring buffer(32768, L'\0');
    buffer.resize(::GetShortPathNameW(proj.c_str(), buffer.data(), static_cast<DWORD>(buffer.size())));
    const fs::path alias(buffer);
    if (alias.empty() || alias.filename() == proj.filename()) {
        MESSAGE("this drive has no short names");
        return;
    }
    const auto long_part = proj / "parts" / "block.step+";
    const std::string part = make_block(t, long_part);
    // Every mix of the two spellings: the folder saved into, the part and the project.
    int n = 0;
    for (const auto& into : {proj, alias})
        for (const auto& from : {proj, alias})
            for (const auto& given : {proj, alias}) {
                const auto top = into / "asm" / ("top" + std::to_string(n++) + ".step+");
                CAPTURE(top.string());
                CAPTURE(from.string());
                CAPTURE(given.string());
                t.close(make_assembly(t, from / "parts" / "block.step+", top, given.string()));
                const json source = stored_source(top);
                CHECK(source.at("path") == "../parts/block.step+");
                CHECK(source.value("project_path", std::string()) == "parts/block.step+");
                CHECK(doc::stepplus_open(top.string()).doc.value("project_root", std::string()) == "..");
            }
    const std::string drawing =
        doc::drawing_new(json::object(), json::object(), "Block drawing", part).at("doc_id");
    const auto sheet = alias / "drawings" / "block.draw+";
    fs::create_directories(sheet.parent_path());
    doc::drawing_save_standalone(drawing, sheet.string());
    doc::drawing_close(drawing);
    const json source = doc::editable_container_open(sheet.string(), "aicad.draw+/", ".draw+").doc.at("source");
    CHECK(source.at("step_plus_rel_path") == "../parts/block.step+");
    CHECK(source.value("project_path", std::string()) == "parts/block.step+");
}
#endif

TEST_CASE("a copied project with nested sub-assemblies opens on another OS") {
    TempRoot t("nested");
    const auto proj = t.dir / "proj";
    make_block(t, proj / "parts" / "block.step+");
    const auto sub = proj / "sub" / "sub.step+";
    t.close(make_assembly(t, proj / "parts" / "block.step+", sub));
    const auto top = proj / "top.step+";
    t.close(make_assembly(t, sub, top));
    // Windows wrote both levels.
    store_reference(sub, "..\\parts\\block.step+");
    store_reference(top, "sub\\sub.step+");
    const auto copy = t.dir / "Copied Project";
    fs::copy(proj, copy, fs::copy_options::recursive);
    fs::remove_all(proj);
    CHECK(bodies_after_open(t, copy / "top.step+") == 1);
}

TEST_CASE("a standalone drawing finds its model after the project moves to another OS") {
    TempRoot t("drawing");
    const auto proj = t.dir / "proj";
    const auto model = proj / "parts" / "block.step+";
    const std::string part = make_block(t, model);
    const json created = doc::drawing_new(json::object(), json::object(), "Block drawing", part);
    const std::string drawing = created.at("doc_id").get<std::string>();
    const auto sheet = proj / "drawings" / "block.draw+";
    fs::create_directories(sheet.parent_path());
    doc::drawing_save_standalone(drawing, sheet.string());
    doc::drawing_close(drawing);
    t.close(part);
    CHECK(doc::editable_container_open(sheet.string(), "aicad.draw+/", ".draw+")
              .doc.at("source").at("step_plus_rel_path") == "../parts/block.step+");

    // Saved on Windows with another letter case, then the project folder was copied.
    auto archive = doc::editable_container_open(sheet.string(), "aicad.draw+/", ".draw+");
    archive.doc["source"]["step_plus_rel_path"] = "..\\Parts\\Block.step+";
    doc::editable_container_save(archive.doc, sheet.string(), archive.extra, "aicad.draw+/1",
                                 "drawing", ".draw+");
    const auto copy = t.dir / "copy";
    fs::copy(proj, copy, fs::copy_options::recursive);
    const std::string opened = t.keep(doc::doc_open((copy / "parts" / "block.step+").string()).at("doc_id"));
    const json reopened = doc::drawing_open_standalone((copy / "drawings" / "block.draw+").string());
    CHECK(reopened.at("source_state") == "live");
    CHECK(reopened.at("source_doc_id") == opened);
    doc::drawing_close(reopened.at("drawing_id").get<std::string>());
}

TEST_CASE("native file inspection reads another OS's reference and can relocate it") {
    TempRoot t("inspect");
    const auto proj = t.dir / "proj";
    make_block(t, proj / "parts" / "block.step+");
    const auto top = proj / "asm" / "top.step+";
    t.close(make_assembly(t, proj / "parts" / "block.step+", top));
    store_reference(top, "..\\parts\\block.step+");
    const json inspected = doc::native_file_operations(
        {{"action", "inspect"}, {"paths", json::array({top.string()})}});
    REQUIRE_MESSAGE(inspected.at("ok") == true, inspected.dump());
    const json& dep = inspected.at("files")[0].at("dependencies")[0];
    CHECK(dep.at("supported") == true);
    CHECK(dep.at("exists") == true);
    CHECK(dep.at("rewrite") == true);
}
