// Feature history of an assembly's parts (host/src/ui/feature_tree_nested.cpp), read from files. What the
// tree shows is the same with and without the geometry text of imports, and a file above the limits of
// contracts/stepplus.md §50 is not read. With a file as argument: reads it once, for measuring.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/doc_mirror.h"
#include "doc/geometry_text.h"
#include "miniz.h"
#include "ui/feature_tree_nested.h"

namespace ui::anim { void wakeLoop() {} }

namespace {
const nlohmann::json g_live = {{"name", "Live"}, {"features", {{{"id", "f9"}, {"type", "box"}}}}};
}
const nlohmann::json& core::DocMirrorSnapshot::tree() const { return g_live; }

namespace {

using nlohmann::json;
namespace fs = std::filesystem;
namespace doc = chudware::doc;

[[noreturn]] void fail(const char* expression, int line) {
    std::fprintf(stderr, "test_feature_tree_nested.cpp:%d: CHECK failed: %s\n", line, expression);
    std::exit(1);
}
#define CHECK(expression) ((expression) ? static_cast<void>(0) : fail(#expression, __LINE__))

std::shared_ptr<const ui::NestedDocument> read(const fs::path& path) {
    for (int i = 0; i < 6000; ++i) {
        auto document = ui::featureTreeNestedDocument(path.string());
        if (document->state != ui::NestedDocumentState::Loading) return document;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    fail("the document was read", __LINE__);
}

fs::path write(const fs::path& path, const std::string& text, mz_uint compression = MZ_BEST_SPEED) {
    mz_zip_archive zip{};
    CHECK(mz_zip_writer_init_file(&zip, path.string().c_str(), 0));
    CHECK(mz_zip_writer_add_mem(&zip, "document.json", text.data(), text.size(), compression));
    CHECK(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
    return path;
}

// Base64 digits that deflate no further than those of a real import.
std::string geometry(std::size_t size) {
    std::string text;
    text.reserve(size + 4);
    std::uint64_t state = 1;
    while (text.size() < size) {
        state = state * 6364136223846793005u + 1442695040888963407u;
        for (int i = 0; i < 4; ++i)
            text += "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"[state >> (58 - 6 * i) & 63];
    }
    return text;
}

json part(const std::string& text) {
    return {{"schema", "aicad.part/1"}, {"name", "Scan"}, {"material", {{"key", "alu_6061"}}},
            {"features", {{{"id", "f1"}, {"type", "import"}, {"name", "Scan \"1\""}, {"folder", "Imports"},
                           {"params", {{"format", "stl"}, {"abc\"embedded_brep", "xyz"}, {"embedded_brep", text}}}},
                          {{"id", "f2"}, {"type", "sketch"}, {"name", "Profile"}},
                          {{"id", "f3"}, {"type", "extrude"}, {"params", {{"mode", "cut"}}},
                           {"refs", {{"profile", {{{"kind", "region"}, {"sketch", "f2"}}}}}}}}},
            {"components", {{{"id", "k1"}, {"name", "Pin"}, {"fixed", true}, {"source", {{"path", "pin.step+"}}}}}}};
}

void check_shown(const ui::NestedDocument& shown, const json& document, const fs::path& folder) {
    CHECK(shown.state == ui::NestedDocumentState::Ready);
    CHECK(shown.error.empty());
    CHECK(shown.name == "Scan" && shown.schema == "aicad.part/1" && shown.materialKey == "alu_6061");
    CHECK(shown.features.size() == 3);
    for (std::size_t i = 0; i < 3; ++i) {
        const json& feature = document["features"][i];
        const ui::NestedFeature& row = shown.features[i];
        CHECK(row.id == feature["id"] && row.type == feature["type"]);
        CHECK(row.name == feature.value("name", row.id) && row.folder == feature.value("folder", ""));
        json without = feature;
        if (i == 0) without["params"]["embedded_brep"] = "";
        CHECK(row.raw == without);
    }
    CHECK(shown.childrenOf.at("f3") == std::vector<std::size_t>{1} && shown.nestedSketches.count("f2"));
    CHECK(shown.components.size() == 1 && shown.components[0].name == "Pin" && shown.components[0].fixed);
    CHECK(shown.components[0].sourceAbsPath == ui::featureTreeCanonicalPath((folder / "pin.step+").string()));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        const auto document = read(argv[1]);
        std::printf("state %d, %zu features\n", static_cast<int>(document->state), document->features.size());
        return 0;
    }
    const fs::path folder = fs::temp_directory_path() /
        ("chudware_nested_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(folder);

    for (const std::string& text : {std::string("QUJD+/=="), std::string("17"), geometry(68'000'000)}) {
        const json document = part(text);
        const auto path = write(folder / ("part" + std::to_string(text.size()) + ".step+"), document.dump(2));
        check_shown(*read(path), document, folder);
    }

    // Above the limits: too much beside the geometry text, text that deflates to nothing, and no
    // document at all.
    const auto refused = [](const fs::path& path) {
        const auto document = read(path);
        CHECK(document->state == ui::NestedDocumentState::Unreadable && document->features.empty());
        CHECK(document->error == "Native component has no readable document.json");
    };
    json large = part("QUJD");
    large["note"] = geometry(doc::kMaxEditableEntryBytes);
    refused(write(folder / "note.step+", large.dump(), MZ_NO_COMPRESSION));
    refused(write(folder / "ratio.step+", part(std::string(doc::kMaxEditableEntryBytes, 'A')).dump()));
    refused(write(folder / "empty.step+", ""));
    CHECK(read(write(folder / "bad.step+", R"({"features": [)"))->error.rfind("Invalid component document", 0) == 0);
    CHECK(read(folder / "absent.step+")->state == ui::NestedDocumentState::Missing);

    std::error_code ec;
    fs::remove_all(folder, ec);
    std::puts("nested documents: all checks passed");
    return 0;
}
