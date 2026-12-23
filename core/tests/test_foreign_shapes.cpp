// Geometry that this computer did not write is read by the shape worker (doc/foreign_shapes.h,
// contracts/shape_build_worker.md v7): what comes back is the same geometry, damaged data costs
// the worker and nothing else, and geometry written here never waits for a worker.
#include <doctest/doctest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include <BRepGProp.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepTools.hxx>
#include <BRep_Tool.hxx>
#include <GProp_GProps.hxx>
#include <Poly_Triangulation.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedMapOfShape.hxx>
#include <TopoDS.hxx>

#include "doc/document.h"
#include "doc/foreign_shapes.h"
#include "doc/formats.h"
#include "doc/session.h"
#include "doc/stepplus.h"
#include "environment_test_support.h"
#include "util/process_isolation.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>
#endif

using namespace chudware::doc;
using nlohmann::json;
namespace fs = std::filesystem;
using doctest::Approx;

namespace {

struct Variable {
    std::string name, previous;
    bool had = false;
    Variable(const char* variable, const std::string& value) : name(variable) {
        if (const char* old = std::getenv(variable)) {
            had = true;
            previous = old;
        }
        set(value);
    }
    void set(const std::string& value) {
        REQUIRE(chudware::test::setEnvironment(name.c_str(), value.c_str()) == 0);
    }
    ~Variable() {
        chudware::test::setOrUnsetEnvironment(name.c_str(), had ? previous.c_str() : nullptr);
    }
};

// Every worker started while this lives ends the way `kind` says.
struct WorkerFault : Variable {
    explicit WorkerFault(const std::string& kind) : Variable("CHUDWARE_TEST_DECODE_FAULT", kind) {}
};

struct Folder {
    fs::path path;
    Folder() {
        path = fs::temp_directory_path() /
               ("chudware-foreign-" + std::to_string(std::random_device{}()));
        fs::create_directories(path);
    }
    ~Folder() {
        drain_background_tasks();
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
    std::string file(const std::string& name) const { return (path / fs::u8path(name)).u8string(); }
};

double volume(const TopoDS_Shape& shape) {
    GProp_GProps props;
    BRepGProp::VolumeProperties(shape, props);
    return props.Mass();
}

int count(const TopoDS_Shape& shape, TopAbs_ShapeEnum kind) {
    TopTools_IndexedMapOfShape map;
    TopExp::MapShapes(shape, kind, map);
    return map.Extent();
}

std::string bytes_of(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write_file(const std::string& path, const std::string& bytes) {
    std::ofstream(fs::u8path(path), std::ios::binary) << bytes;
}

std::string brep_text(const TopoDS_Shape& shape) {
    std::ostringstream out;
    BRepTools::Write(shape, out);
    return out.str();
}

std::string base64(const std::string& in) {
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < in.size(); i += 3) {
        unsigned v = static_cast<unsigned char>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<unsigned char>(in[i + 1]) << 8;
        if (i + 2 < in.size()) v |= static_cast<unsigned char>(in[i + 2]);
        out += digits[v >> 18];
        out += digits[(v >> 12) & 63];
        out += i + 1 < in.size() ? digits[(v >> 6) & 63] : '=';
        out += i + 2 < in.size() ? digits[v & 63] : '=';
    }
    return out;
}

TopoDS_Shape meshed_cylinder() {
    const TopoDS_Shape shape = BRepPrimAPI_MakeCylinder(5.0, 12.0).Shape();
    BRepMesh_IncrementalMesh(shape, 0.1);
    return shape;
}

template <typename Read>
std::string error_of(Read read) {
    try {
        read();
    } catch (const std::exception& e) {
        return e.what();
    }
    return {};
}

json import_document(const std::string& blob) {
    return {{"kind", "part"}, {"name", "Foreign"}, {"units", "mm"}, {"schema_version", 1},
            {"features", json::array({{{"id", "f1"}, {"type", "import"}, {"name", "Import1"},
                                       {"params", {{"format", "brep"},
                                                   {"embedded_brep", blob}}}}})}};
}

}  // namespace

TEST_CASE("the worker returns the bodies it was given") {
    const TopoDS_Shape cylinder = meshed_cylinder();
    gp_Trsf move;
    move.SetTranslation(gp_Vec(100, 0, 0));
    const TopoDS_Shape moved = cylinder.Moved(TopLoc_Location(move));  // the same TShape
    const std::vector<TopoDS_Shape> bodies{cylinder, moved, BRepPrimAPI_MakeBox(1, 2, 3).Shape()};
    const auto back = read_saved_bodies(brep_cache_encode(bodies), /*verified=*/false);

    REQUIRE(back.size() == 3);
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        CHECK(volume(back[i]) == Approx(volume(bodies[i])).epsilon(1e-12));
        for (const auto kind : {TopAbs_FACE, TopAbs_EDGE, TopAbs_VERTEX})
            CHECK(count(back[i], kind) == count(bodies[i], kind));
    }
}

TEST_CASE("meshes, orientations and normals come through a checkpoint table") {
    const TopoDS_Shape cylinder = meshed_cylinder();
    std::ostringstream out(std::ios::binary);
    chudware::util::write_shape_table(out, {cylinder});
    const auto back = read_checkpoint_shapes(out.str(), 1, /*verified=*/false);
    REQUIRE(back.size() == 1);
    TopTools_IndexedMapOfShape before, after;
    TopExp::MapShapes(cylinder, TopAbs_FACE, before);
    TopExp::MapShapes(back[0], TopAbs_FACE, after);
    REQUIRE(after.Extent() == before.Extent());
    for (int i = 1; i <= before.Extent(); ++i) {
        TopLoc_Location where;
        const auto a = BRep_Tool::Triangulation(TopoDS::Face(before(i)), where);
        const auto b = BRep_Tool::Triangulation(TopoDS::Face(after(i)), where);
        REQUIRE_FALSE(b.IsNull());
        CHECK(b->NbTriangles() == a->NbTriangles());
        CHECK(b->HasNormals() == a->HasNormals());
        CHECK(after(i).Orientation() == before(i).Orientation());
    }
}

TEST_CASE("shapes in a checkpoint table stay shared after the worker") {
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(4, 5, 6).Shape();
    TopTools_IndexedMapOfShape faces;
    TopExp::MapShapes(box, TopAbs_FACE, faces);
    std::ostringstream out(std::ios::binary);
    chudware::util::write_shape_table(out, {box, faces(3), box});
    const auto back = read_checkpoint_shapes(out.str(), 3, /*verified=*/false);
    REQUIRE(back.size() == 3);
    CHECK(back[0].IsSame(back[2]));
    TopTools_IndexedMapOfShape again;
    TopExp::MapShapes(back[0], TopAbs_FACE, again);
    CHECK(again.FindIndex(back[1]) == 3);
    // A table that promises more than it holds.
    CHECK(error_of([&] { read_checkpoint_shapes(out.str(), 9, false); }).find("damaged") !=
          std::string::npos);
}

TEST_CASE("damaged geometry costs the worker and nothing else") {
    const std::string blob = brep_cache_encode({meshed_cylinder()});
    std::mt19937 random(20261222);
    // Whatever each of these does to the kernel's reader, this process goes on and gets either
    // an error in words or shapes that passed the worker's check.
    int refused = 0;
    for (int round = 0; round < 12; ++round) {
        std::string damaged = blob;
        if (round < 3) {
            damaged.resize(blob.size() * (round + 1) / 4);
        } else {
            for (int i = 0; i < round * 4; ++i)
                damaged[8 + random() % (damaged.size() - 8)] = static_cast<char>(random());
        }
        std::vector<TopoDS_Shape> shapes;
        const std::string error = error_of([&] { shapes = read_saved_bodies(damaged, false); });
        CHECK(shape_defect(shapes) == nullptr);
        if (error.empty()) continue;
        ++refused;
        INFO(error);
        CHECK(error.find("cache.brep: the geometry data is damaged") == 0);
    }
    CHECK(refused >= 3);
    CHECK(read_saved_bodies(blob, false).size() == 1);
}

TEST_CASE("a worker that stops or never ends becomes an error in words") {
    const std::string blob = brep_cache_encode({BRepPrimAPI_MakeBox(1, 1, 1).Shape()});
    {
        WorkerFault fault("crash");
        CHECK(error_of([&] { read_saved_bodies(blob, false); }) ==
              "cache.brep: the geometry data is damaged (its reader stopped unexpectedly)");
        CHECK(read_saved_bodies(blob, /*verified=*/true).size() == 1);  // no worker involved
    }
    {
        WorkerFault fault("unavailable");
        const std::string error = error_of([&] { read_saved_bodies(blob, false); });
        CHECK(error.find("geometry helper (chudware-shape-build-worker) could not start") !=
              std::string::npos);
        CHECK(error.find("reinstall Chudware") != std::string::npos);
    }
    {
        WorkerFault fault("hang");
        chudware::util::set_shape_decode_limit(std::chrono::milliseconds(3000));
        const auto start = std::chrono::steady_clock::now();
        CHECK(error_of([&] { read_saved_bodies(blob, false); }) ==
              "cache.brep: the geometry data did not finish reading in the time allowed");
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));
        chudware::util::set_shape_decode_limit(std::chrono::milliseconds(0));
    }
    CHECK(read_saved_bodies(blob, false).size() == 1);
}

#if defined(_WIN32) || defined(__linux__)
TEST_CASE("the worker can neither write a file nor start a program") {
    Folder folder;
    Variable where("CHUDWARE_TEST_DECODE_DIR", folder.path.string());
    WorkerFault fault("rights");
    const std::string blob = brep_cache_encode({BRepPrimAPI_MakeBox(1, 1, 1).Shape()});
    CHECK(error_of([&] { read_saved_bodies(blob, false); }) == "cache.brep: can:");
    CHECK(fs::is_empty(folder.path));
}
#endif

#if defined(_WIN32)
// What this process creates belongs to Administrators and the system, as in an elevated session.
struct ElevatedDefaults {
    HANDLE token = nullptr;
    std::vector<unsigned char> previous;
    ElevatedDefaults() {
        REQUIRE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_ADJUST_DEFAULT, &token));
        DWORD size = 0;
        GetTokenInformation(token, TokenDefaultDacl, nullptr, 0, &size);
        previous.resize(size);
        REQUIRE(GetTokenInformation(token, TokenDefaultDacl, previous.data(), size, &size));
        PSECURITY_DESCRIPTOR described = nullptr;
        REQUIRE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;BA)(A;;GA;;;SY)", SDDL_REVISION_1, &described, nullptr));
        TOKEN_DEFAULT_DACL elevated{};
        BOOL present = FALSE, defaulted = FALSE;
        const bool set =
            GetSecurityDescriptorDacl(described, &present, &elevated.DefaultDacl, &defaulted) &&
            SetTokenInformation(token, TokenDefaultDacl, &elevated, sizeof(elevated));
        LocalFree(described);
        REQUIRE(set);
    }
    ~ElevatedDefaults() {
        SetTokenInformation(token, TokenDefaultDacl, previous.data(), sizeof(TOKEN_DEFAULT_DACL));
        CloseHandle(token);
    }
};

TEST_CASE("the worker reads geometry for a program that runs as administrator") {
    const std::string blob = brep_cache_encode({BRepPrimAPI_MakeBox(1, 1, 1).Shape()});
    ElevatedDefaults elevated;
    CHECK(error_of([&] { CHECK(read_saved_bodies(blob, false).size() == 1); }) == "");
}

TEST_CASE("the worker reads a file that it may not open itself") {
    Folder folder;
    for (const std::string format : {"brep", "step", "iges"}) {
        CAPTURE(format);
        const std::string path = folder.file("private." + format);
        export_bodies({BRepPrimAPI_MakeBox(10, 20, 30).Shape()}, path, format);
        // Readable from this process's integrity level upwards; the worker's is lower.
        PSECURITY_DESCRIPTOR label = nullptr;
        REQUIRE(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"S:(ML;;NWNRNX;;;ME)", SDDL_REVISION_1, &label, nullptr));
        const BOOL labelled = SetFileSecurityW(fs::u8path(path).c_str(), LABEL_SECURITY_INFORMATION, label);
        LocalFree(label);
        REQUIRE(labelled);
        CHECK(error_of([&] { CHECK(import_bodies(path, format).size() == 1); }) == "");
    }
}
#endif

TEST_CASE("STEP, IGES and BREP files are read by the worker") {
    Folder folder;
    const TopoDS_Shape box = BRepPrimAPI_MakeBox(10, 20, 30).Shape();
    const TopoDS_Shape rod = BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(50, 0, 0), gp::DZ()), 3, 9).Shape();
    for (const std::string format : {"brep", "step", "iges"}) {
        CAPTURE(format);
        const std::string path = folder.file("caf\xc3\xa9 part." + format);
        export_bodies({box, rod}, path, format);
        const auto direct = read_kernel_bodies(path, format);
        const auto bodies = import_bodies(path, format);
        REQUIRE(bodies.size() == direct.size());
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            CHECK(bodies[i].first == direct[i].first);
            CHECK(count(bodies[i].second, TopAbs_FACE) == count(direct[i].second, TopAbs_FACE));
            CHECK(volume(bodies[i].second) == Approx(volume(direct[i].second)).epsilon(1e-9));
        }
        {
            WorkerFault fault("crash");
            const std::string error = error_of([&] { import_bodies(path, format); });
            INFO(error);
            CHECK(error.find("its reader stopped unexpectedly") != std::string::npos);
        }
        const std::string bytes = bytes_of(fs::u8path(path));
        write_file(path, bytes.substr(0, bytes.size() / 3));
        try {
            import_bodies(path, format);
            CHECK(format == "iges");  // its reader takes what is there
        } catch (const OpError& error) {
            CHECK(error.code == "import_failed");
            CHECK(std::string(error.what()).find("cannot read") == 0);
        }
    }
}

TEST_CASE("embedded geometry written here is read here, any other by the worker") {
    const std::string text = brep_text(BRepPrimAPI_MakeBox(7, 8, 9).Shape());
    const std::string foreign = base64(text + "\n");
    const std::string local = shape_to_brep_b64(BRepPrimAPI_MakeBox(7, 8, 9.5).Shape());
    {
        WorkerFault fault("crash");
        CHECK(volume(brep_b64_to_shape(local)) == Approx(7 * 8 * 9.5));
        std::string why;
        CHECK(brep_b64_to_shape(foreign, &why).IsNull());
        CHECK(why == "the geometry data is damaged (its reader stopped unexpectedly)");

        const auto built = compile_document(import_document(foreign), json::object());
        REQUIRE(built.statuses.size() == 1);
        CHECK_FALSE(built.statuses[0].ok);
        const std::string error = built.statuses[0].error;
        INFO(error);
        CHECK(error.find("the geometry stored in this file cannot be used") != std::string::npos);
    }
    CHECK(volume(brep_b64_to_shape(foreign)) == Approx(7 * 8 * 9));
    const auto built = compile_document(import_document(foreign), json::object());
    REQUIRE(built.shapes.size() == 1);
    CHECK(volume(built.shapes[0]) == Approx(7 * 8 * 9));
}

TEST_CASE("signing a document here does not vouch for geometry that came with it") {
    Folder folder;
    Variable state("CHUDWARE_CELL_STATE", (folder.path / "alice").string());
    const std::string foreign = base64(brep_text(BRepPrimAPI_MakeBox(3, 4, 5).Shape()) + "\n\n");
    const std::string local = shape_to_brep_b64(BRepPrimAPI_MakeBox(3, 4, 5.5).Shape());
    for (const bool ours : {false, true}) {
        CAPTURE(ours);
        const json doc = import_document(ours ? local : foreign);
        const std::string path = folder.file(ours ? "ours.step+" : "theirs.step+");
        stepplus_save(doc, path, {{"cache.json", "{}"}});
        const auto archive = stepplus_open(path);
        const json envelope = json::parse(archive.extra.at("cache.provenance"));
        const json listed = envelope.at("manifest").at("local_geometry");
        CHECK(listed.size() == (ours ? 1u : 0u));
        CHECK(stepplus_cache_verified(doc, archive.extra));
    }
    CHECK_FALSE(embedded_geometry_trusted(cache_member_sha256(foreign)));
    CHECK(embedded_geometry_trusted(cache_member_sha256(local)));
}

TEST_CASE("a received file opens from its caches through the worker, and without them if it must") {
    Folder folder;
    Variable state("CHUDWARE_CELL_STATE", (folder.path / "alice").string());
    const std::string path = folder.file("part.step+");
    const std::string id = doc_new("part", "Received").at("doc_id");
    const auto length = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    doc_apply_ops(id, -1, json::array({{{"op", "add_feature"},
        {"feature", {{"type", "box"}, {"name", "Block"},
                     {"params", {{"length", length(40)}, {"width", length(30)},
                                 {"height", length(10)}}}}}}}), false);
    REQUIRE(doc_save(id, path).at("cache").at("written") == true);
    REQUIRE(doc_close(id));
    drain_background_tasks();

    const auto open_volume = [&](const std::string& trust, bool from_cache) {
        const json opened = doc_open(path);
        INFO(opened.dump().substr(0, 2000));
        CHECK(opened.at("cache_trust") == trust);
        CHECK(opened.at("cache").contains("hydrate_error") != from_cache);
        CHECK(opened.at("volume").get<double>() == Approx(40.0 * 30.0 * 10.0));
        REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
        drain_background_tasks();
    };
    {
        WorkerFault fault("crash");  // its own file needs no worker
        open_volume("verified", true);
    }
    state.set((folder.path / "bob").string());
    open_volume("unverified", true);
    state.set((folder.path / "carol").string());
    WorkerFault fault("crash");
    open_volume("unverified", false);
}
