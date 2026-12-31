// Doc-geometry writer regression — every writer that turns a document into geometry.
//
// Bug 1: doc_export_step / doc_export_file / doc_export_estimate built their writer input
// from compile_document(s.doc). An assembly doc has NO features of its own — its geometry
// is the loaded components placed by the solved mates (compile_assembly) — so
// compile_document returned zero shapes and every export of an assembly threw
// "document has no bodies to export". The fix routes assembly docs through a
// gather_export_shapes() that world-places each component body.
//
// Bug 2: doc_save wrote thumbnail/meta/document + the cache.* entries and NO
// `geometry.step`, so the .step+ container's whole backward-compatibility promise
// (contracts/stepplus.md §1: "AP214 snapshot of the last successful rebuild, all bodies …
// omitted only if the document has never rebuilt successfully") was unmet — no foreign CAD
// could open a Chudware native file. doc_save now embeds it for parts (compiled bodies) and
// assemblies (the flattened world-placed component bodies).
//
// This test builds a two-component assembly from two STEP files and verifies the
// interchange (STEP) + native (doc_export_step) + mesh (STL) writers all emit the
// assembled geometry (both component solids), not an empty file — then that a saved
// .step+ carries a real, re-importable geometry.step for both a part and an assembly.
#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <sys/resource.h>
#endif

#ifdef _WIN32
#include <winerror.h>
#endif

#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepGProp.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <Bnd_Box.hxx>
#include <GProp_GProps.hxx>
#include <TopoDS_Shape.hxx>
#include <gp_Pnt.hxx>
#include <TopLoc_Location.hxx>
#include <gp_Dir.hxx>
#include <gp_Vec.hxx>
#include <gp_Trsf.hxx>
#include <gp_Ax2.hxx>
#include <gp_Ax1.hxx>
#include <miniz.h>

#include "doc/assembly.h"
#include "doc/formats.h"
#include "doc/native_policy.h"
#include "doc/session.h"
#include "doc/stepplus.h"

using nlohmann::json;
namespace fs = std::filesystem;

namespace {
// Separate processes can share TEMP. Never reuse or clean up another run's files.
struct ExportTempDir {
    fs::path path = fs::temp_directory_path() /
                    ("cw-asmexp-" + std::to_string(std::random_device{}()));

    ExportTempDir() { REQUIRE(fs::create_directory(path)); }
    ~ExportTempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

fs::path tmp(const std::string& name) {
    static const ExportTempDir dir;
    return dir.path / name;
}

// A just-replaced source can still be under a transient Windows sharing
// lock. Retry only the fixture deletion, after all cache assertions. A
// persistent lock, missing source or other error must still fail the test.
void remove_cache_source(const fs::path& path) {
    std::error_code ec;
    bool removed = fs::remove(path, ec);
#ifdef _WIN32
    const std::error_code busy(ERROR_SHARING_VIOLATION, std::system_category());
    for (int i = 0; i < 20 && ec == busy; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        removed = fs::remove(path, ec);
    }
#endif
    REQUIRE_MESSAGE(removed, path.string() << " " << ec.message());
}

// Build a two-component assembly: box A at the origin, box B offset along +X so the two
// solids stay disjoint (no mates -> floating components rest at their source frame).
std::string make_two_part_assembly(const fs::path& a_step, const fs::path& b_step) {
    chudware::doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 10.0).Shape()},
                              a_step.string(), "step");
    chudware::doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(50, 0, 0), 10.0, 10.0, 10.0).Shape()},
                              b_step.string(), "step");
    json nresp = chudware::doc::doc_new("assembly", "asm_export_test");
    const std::string did = nresp.at("doc_id").get<std::string>();
    json ops = json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", a_step.string()}}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", b_step.string()}}}},
    });
    chudware::doc::doc_apply_ops(did, -1, ops, false);
    return did;
}

// The container's entries, in archive ORDER, as (name, stored?, bytes) — read straight out
// of the ZIP rather than through our own reader, because what a foreign tool sees is the
// file, not chudware::doc's notion of which entries it owns.
struct ZipEntry { std::string name; bool stored = false; std::string data; };
std::vector<ZipEntry> container_entries(const fs::path& path) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_reader_init_file(&zip, path.string().c_str(), 0));
    std::vector<ZipEntry> out;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        mz_zip_archive_file_stat st;
        REQUIRE(mz_zip_reader_file_stat(&zip, i, &st));
        ZipEntry e;
        e.name = st.m_filename;
        e.stored = (st.m_method == 0);
        e.data.resize((std::size_t)st.m_uncomp_size);
        if (!e.data.empty())
            REQUIRE(mz_zip_reader_extract_to_mem(&zip, i, e.data.data(), e.data.size(), 0));
        out.push_back(std::move(e));
    }
    mz_zip_reader_end(&zip);
    return out;
}

// The geometry.step member's bytes, or "" when the container carries none.
std::string geometry_step_of(const fs::path& container) {
    for (const ZipEntry& e : container_entries(container))
        if (e.name == "geometry.step") return e.data;
    return std::string();
}

// The geometry.step bytes carried by a saved container, re-imported through the same lane a
// foreign reader uses. Returns the solids OCCT recovered from the entry.
std::vector<TopoDS_Shape> reimport_geometry_step(const std::string& step_bytes,
                                                 const fs::path& scratch) {
    std::ofstream out(scratch, std::ios::binary | std::ios::trunc);
    out.write(step_bytes.data(), (std::streamsize)step_bytes.size());
    out.close();
    std::vector<TopoDS_Shape> solids;
    for (auto& named : chudware::doc::import_bodies(scratch.string(), "step"))
        if (!named.second.IsNull()) solids.push_back(named.second);
    return solids;
}

double total_volume(const std::vector<TopoDS_Shape>& solids) {
    double v = 0.0;
    for (const TopoDS_Shape& s : solids) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        v += std::abs(props.Mass());
    }
    return v;
}

void save_box_part(const fs::path& path) {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "nested_source").at("doc_id").get<std::string>();
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "survivor"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}
        }}}
    }), false);
    const json saved = doc_save(id, native_policy::path_utf8(path));
    REQUIRE_MESSAGE(!saved.contains("code"), saved.dump());
    REQUIRE(doc_close(id));
}

std::pair<std::string, json> insert_native_source(const fs::path& path) {
    using namespace chudware::doc;
    const std::string id = doc_new("assembly", "nested_parent").at("doc_id").get<std::string>();
    json response = doc_apply_ops(id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", native_policy::path_utf8(path)}}}, {"fixed", true}}
    }), false);
    return {id, std::move(response)};
}
}  // namespace

TEST_CASE("saving an assembly keeps its STEP geometry until a body changes or moves") {
    using namespace chudware::doc;
    const fs::path part = tmp("kept_step_part.step+"), file = tmp("kept_step_asm.step+");
    save_box_part(part);
    const std::string id = insert_native_source(part).first;
    const auto edit = [&](json change) {
        change["op"] = "asm_edit_component";
        change["id"] = "k1";
        doc_apply_ops(id, -1, json::array({std::move(change)}), false);
        // The STEP header records the second it was written.
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        const json saved = doc_save(id, native_policy::path_utf8(file));
        REQUIRE_MESSAGE(saved.value("cache", json::object()).value("skipped_reason", "") == "",
                        saved.dump());
        return geometry_step_of(file);
    };
    const std::string first = edit({{"name", "first"}});
    REQUIRE_FALSE(first.empty());
    CHECK(edit({{"name", "second"}}) == first);
    const std::string moved = edit({{"transform",
        {1.0, 0.0, 0.0, 30.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0}}});
    const auto solids = reimport_geometry_step(moved, tmp("kept_step_moved.step"));
    REQUIRE(solids.size() == 1);
    GProp_GProps volume;
    BRepGProp::VolumeProperties(solids[0], volume);
    GProp_GProps before;
    BRepGProp::VolumeProperties(
        reimport_geometry_step(first, tmp("kept_step_first.step")).at(0), before);
    CHECK(volume.CentreOfMass().X() - before.CentreOfMass().X() == doctest::Approx(30.0));

    const std::string source = doc_open(native_policy::path_utf8(part), false).at("doc_id");
    doc_apply_ops(source, -1, json::array({
        {{"op", "edit_feature"}, {"id", "f1"}, {"params", {{"height", 25.0}}}}
    }), false);
    doc_save(source, native_policy::path_utf8(part));
    const std::string taller = edit({{"name", "third"}});
    CHECK(total_volume(reimport_geometry_step(taller, tmp("kept_step_taller.step"))) ==
          doctest::Approx(2500.0));
}

TEST_CASE("kept STEP geometry carries nothing but shapes and places") {
    using namespace chudware::doc;
    const fs::path part = tmp("bare_step_part.step+"), file = tmp("bare_step_asm.step+"),
                   fresh = tmp("bare_step_fresh.step+");
    save_box_part(part);
    const std::string id = insert_native_source(part).first;
    // The header has the time; the writer numbers its products across the whole process.
    const auto data = [](const std::string& step) {
        return std::regex_replace(step.substr(step.find("DATA;")), std::regex("Product [0-9]+"),
                                  "Product");
    };
    doc_save(id, native_policy::path_utf8(file));
    doc_apply_ops(id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", "k1"}, {"name", "renamed_component"}},
        {{"op", "set_appearance"}, {"id", "k1"}, {"color", {1.0, 0.0, 0.0}}}
    }), false);
    doc_save(id, native_policy::path_utf8(file));
    const std::string kept = geometry_step_of(file);
    REQUIRE_FALSE(kept.empty());

    // Another session has nothing to keep and writes all of it.
    const std::string other =
        doc_open(native_policy::path_utf8(file), false).at("doc_id").get<std::string>();
    doc_save(other, native_policy::path_utf8(fresh));
    CHECK(data(kept) == data(geometry_step_of(fresh)));
}

TEST_CASE("moving a component while its assembly is saved never keeps the old place") {
    using namespace chudware::doc;
    const fs::path part = tmp("racing_part.step+"), file = tmp("racing_asm.step+");
    save_box_part(part);
    const std::string id = insert_native_source(part).first;
    const auto move = [&](double x) {
        json op = {{"op", "asm_edit_component"}, {"id", "k1"},
                   {"transform", {1.0, 0.0, 0.0, x, 0.0, 1.0, 0.0, 0.0,
                                  0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0}}};
        doc_apply_ops(id, -1, json::array({std::move(op)}), false);
    };
    const auto saved_x = [&] {
        const auto solids = reimport_geometry_step(geometry_step_of(file), tmp("racing.step"));
        REQUIRE(solids.size() == 1);
        GProp_GProps volume;
        BRepGProp::VolumeProperties(solids[0], volume);
        return volume.CentreOfMass().X();
    };
    move(0.0);
    doc_save(id, native_policy::path_utf8(file));
    const double home = saved_x();
    for (int i = 1; i <= 20; ++i) {
        std::thread saving([&] { doc_save(id, native_policy::path_utf8(file)); });
        std::this_thread::sleep_for(std::chrono::microseconds(500 * i));
        move(10.0 * i);
        saving.join();
        doc_save(id, native_policy::path_utf8(file));
        CHECK(saved_x() - home == doctest::Approx(10.0 * i));
    }
}

TEST_CASE("a large document is stored as one ordinary compressed member") {
    json doc = chudware::doc::doc_new("part", "large_member").at("tree");
    std::string text;
    for (int i = 0; text.size() < 3'500'000; ++i) text += std::to_string(i * 7919LL % 1000003) + " ";
    doc["note"] = text;
    const fs::path file = tmp("large_member.step+");
    chudware::doc::stepplus_save(doc, file.string(), {});
    bool found = false;
    for (const ZipEntry& entry : container_entries(file)) {
        if (entry.name != "document.json") continue;
        found = true;
        CHECK_FALSE(entry.stored);
        CHECK(json::parse(entry.data).at("note") == text);
    }
    CHECK(found);
    CHECK(fs::file_size(file) < text.size() / 2);
    CHECK(chudware::doc::stepplus_open(file.string()).doc.at("note") == text);
}

#ifndef _WIN32
TEST_CASE("a save that runs out of space leaves the saved file as it was") {
    using namespace chudware::doc;
    const fs::path file = tmp("no_space.step+");
    json doc = doc_new("part", "no_space").at("tree");
    stepplus_save(doc, file.string(), {});
    const auto bytes = [&] {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string before = bytes();
    std::mt19937 random(1);
    std::string text;
    while (text.size() < 6'000'000) text += std::to_string(random());
    doc["note"] = text;

    // A file size limit fails the writes just as a full disk does.
    rlimit unlimited{};
    REQUIRE(::getrlimit(RLIMIT_FSIZE, &unlimited) == 0);
    rlimit limited = unlimited;
    limited.rlim_cur = 1'000'000;
    const auto handler = std::signal(SIGXFSZ, SIG_IGN);
    REQUIRE(::setrlimit(RLIMIT_FSIZE, &limited) == 0);
    bool refused = false;
    try {
        stepplus_save(doc, file.string(), {});
    } catch (const OpError&) {
        refused = true;
    }
    ::setrlimit(RLIMIT_FSIZE, &unlimited);
    std::signal(SIGXFSZ, handler);
    CHECK(refused);
    CHECK(bytes() == before);

    stepplus_save(doc, file.string(), {});
    CHECK(stepplus_open(file.string()).doc.at("note") == text);
}
#endif

// --- STEP interchange export of an assembly recovers BOTH component solids. -------------
TEST_CASE("assembly exports to STEP with all component solids (was: empty)") {
    fs::path a = tmp("a.step"), b = tmp("b.step"), out = tmp("asm_out.step");
    const std::string did = make_two_part_assembly(a, b);

    json r = chudware::doc::doc_export_file(did, out.string(), "step", 0.0, 0.0, false, false);
    CHECK(fs::exists(out));
    CHECK(r.value("validated", false));                 // round-trip re-read passed
    CHECK(r.value("expected_solids", 0) == 2);          // both components handed to the writer
    CHECK(r.value("solid_count", 0) >= 2);              // and both re-read out of the file
    CHECK(r.value("bytes", 0.0) > 0.0);

    fs::remove(a); fs::remove(b); fs::remove(out);
}

// --- doc_export_step (native saver / mesher feed / handoff) also sees the assembly. -----
TEST_CASE("assembly exports via doc_export_step (was: no bodies to export)") {
    fs::path a = tmp("c.step"), b = tmp("d.step"), out = tmp("asm_step.step");
    const std::string did = make_two_part_assembly(a, b);

    json r = chudware::doc::doc_export_step(did, out.string());
    CHECK(fs::exists(out));
    CHECK(fs::file_size(out) > 0);
    CHECK(r.contains("path"));

    fs::remove(a); fs::remove(b); fs::remove(out);
}

TEST_CASE("world body dimensions match the solid before and after tessellation") {
    using namespace chudware::doc;
    const auto file = tmp("bounds_cylinder.step");
    export_bodies({BRepPrimAPI_MakeCylinder(11.0, 4.0).Shape()}, file.string(), "step");
    const auto id = doc_import_file(file.string(), "", false, "step").at("doc_id").get<std::string>();
    const auto check = [](const std::string& did) {
        const auto listed = doc_asm_world_bodies(did).at("bodies");
        REQUIRE(listed.size() == 1);
        const auto box = listed.at(0).at("bbox");
        const auto exact = doc_bbox(did, 1);
        for (const auto* key : {"min", "max", "size"}) CHECK(box.at(key) == exact.at(key));
        CHECK(box.at("size")[0].get<double>() == doctest::Approx(22.0));
        CHECK(box.at("size")[2].get<double>() == doctest::Approx(4.0));
    };
    check(id);
    REQUIRE_FALSE(doc_tessellate_bodies(id).empty());
    check(id);
    const auto assembly = insert_native_source(file).first;
    REQUIRE_FALSE(doc_tessellate_bodies(assembly).empty());
    check(assembly);
    fs::remove(file);
}

TEST_CASE("body bounds follow the current world placement without changing document bounds") {
    using namespace chudware::doc;
    const auto did = make_two_part_assembly(tmp("bounds_a.step"), tmp("bounds_b.step"));
    CHECK(doc_bbox(did).at("size")[0].get<double>() == doctest::Approx(60));
    const auto second = doc_bbox(did, 2);
    CHECK(second.at("body_id") == 2);
    CHECK(second.at("min")[0].get<double>() == doctest::Approx(50));
    CHECK(doc_bbox(did, 1).at("min")[0].get<double>() == doctest::Approx(0));
    CHECK(doc_bbox(did, 2) == second);
    CHECK(doc_asm_world_bodies(did).at("bodies")[1].at("bbox").at("min") == second.at("min"));
    CHECK_FALSE(doc_bbox(did).contains("body_id"));
    CHECK_THROWS(doc_bbox(did, 3));
    doc_apply_ops(did, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", "k2"}, {"fixed", true},
         {"transform", {1, 0, 0, 10.25, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}}
    }), false);
    CHECK(doc_bbox(did, 2).at("min")[0].get<double>() == doctest::Approx(60.25));
    CHECK(doc_bbox(did).at("size")[0].get<double>() == doctest::Approx(70.25));
    const auto moved = doc_asm_world_bodies(did).at("bodies")[1].at("bbox");
    CHECK(moved.at("min") == doc_bbox(did, 2).at("min"));
    doc_set_explode_state(did, true, 1.0);
    const auto apart = doc_asm_world_bodies(did, true).at("bodies")[1].at("bbox");
    CHECK(apart.at("size") == moved.at("size"));
    CHECK(doc_asm_world_bodies(did).at("bodies")[1].at("bbox") == moved);
}

TEST_CASE("STEP export preserves assembly names on their own placed solids") {
    using namespace chudware::doc;
    const fs::path plate = tmp("plate.step"), pin = tmp("pin.step");
    export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 4, 5, 6).Shape(),
                   BRepPrimAPI_MakeBox(gp_Pnt(10, 0, 0), 2, 3, 4).Shape()}, plate.string(), "step");
    export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 3, 4, 5).Shape()}, pin.string(), "step");
    const std::string did = doc_new("assembly", "sensor_fixture").at("doc_id");
    auto add = [](const fs::path& path, const std::string& name, int x) {
        return json{{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}},
                    {"name", name}, {"fixed", true},
                    {"transform", {1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
    };
    doc_apply_ops(did, -1, json::array({
        add(plate, "Carrier", 0), add(pin, "Left pin", 30), add(pin, "Muted", 35),
        add(pin, "<invalid>", 40), add(pin, "Sensor's pin", 60), add(pin, "Équerre", 80),
    }), false);
    const json tree = doc_tree(did);
    const auto& comps = (tree.contains("tree") ? tree.at("tree") : tree).at("components");
    doc_apply_ops(did, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", comps.at(2).at("id")}, {"suppressed", true}},
        {{"op", "add_feature"},
         {"feature", {{"type", "asm_linear_pattern"}, {"name", "Pattern"},
                      {"refs", {{"components", json::array({comps.at(1).at("id")})}, {"dir1", "axis.x"}}},
                      {"params", {{"count1", 2}, {"spacing1", 70.0}}}}}},
    }), false);

    const auto roster = doc_asm_world_bodies(did).at("bodies");
    const auto& pattern = roster.back();
    REQUIRE(pattern.at("body_id") != roster.size());
    CHECK(pattern.at("query_body_id") == roster.size());
    CHECK(pattern.at("bbox").at("min") == doc_bbox(did, pattern.at("query_body_id").get<int>()).at("min"));
    CHECK_FALSE(roster.front().contains("query_body_id"));

    for (bool file : {true, false}) {
        const auto out = tmp(file ? "products_file.step" : "products_direct.step");
        if (file) doc_export_file(did, out.string(), "step");
        else doc_export_step(did, out.string());
        // The pin occurs five times: written once, placed five times, like the plate's two solids.
        std::ifstream in(out, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), {}};
        const auto count = [&](const std::string& entity) {
            std::size_t n = 0;
            for (auto at = text.find(entity); at != std::string::npos; at = text.find(entity, at + 1))
                ++n;
            return n;
        };
        CHECK(count("MANIFOLD_SOLID_BREP(") == 3);
        CHECK(count("NEXT_ASSEMBLY_USAGE_OCCURRENCE(") == 7);
        const auto bodies = import_bodies(out.string(), "step");
        REQUIRE(bodies.size() == 7);
        const std::vector<std::string> expected = {
            "Carrier", "Carrier", "Left pin", "Body4", "Sensor's pin", "Équerre", "Left pin#1"};
        const std::vector<double> centres = {2, 11, 31.5, 41.5, 61.5, 81.5, 101.5};
        for (std::size_t i = 0; i < bodies.size(); ++i) {
            GProp_GProps props;
            BRepGProp::VolumeProperties(bodies[i].second, props);
            CHECK(props.CentreOfMass().X() == doctest::Approx(centres[i]));
            CHECK(bodies[i].first == expected[i]);
        }
        const auto selected = doc_import_file(out.string(), "", false, "step",
            {{"keep_bodies", json::array({"Carrier"})}});
        CHECK(selected.at("volume").get<double>() == doctest::Approx(144.0));
    }
}

// --- Mesh-lane (STL) export + the dialog tessellation estimate are assembly-aware too. --
TEST_CASE("assembly exports to STL and estimates a non-empty mesh") {
    fs::path a = tmp("e.step"), b = tmp("f.step"), out = tmp("asm_out.stl");
    const std::string did = make_two_part_assembly(a, b);

    json r = chudware::doc::doc_export_file(did, out.string(), "stl", 0.0, 0.0, false, false);
    CHECK(fs::exists(out));
    CHECK(r.value("bytes", 0.0) > 0.0);

    json est = chudware::doc::doc_export_estimate(did, 0.05, 0.35, false);
    CHECK(est.value("bodies", 0) == 2);                 // both components tessellated
    CHECK(est.value("triangles", 0) > 0);

    fs::remove(a); fs::remove(b); fs::remove(out);
}

// --- contracts/stepplus.md §1: a saved PART container carries a real geometry.step. -----
// The container promises "any other CAD opens the embedded geometry.step". So the assertion
// is not that the member exists — it is that its bytes are an AP214 STEP that re-imports to
// the same body count and the same volume as the document's own rebuild.
TEST_CASE("doc_save embeds an AP214 geometry.step for a part (was: member absent)") {
    const fs::path out = tmp("part_geom.step+");
    const fs::path scratch = tmp("part_geom_extract.step");
    fs::remove(out);

    // 40 x 40 x 20 block with a Ø10 through-bore: a real feature tree ending in a boolean,
    // which is the case a naive compound AsIs transfer writes as one invalid solid.
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json nresp = chudware::doc::doc_new("part", "geom_step_part");
    const std::string did = nresp.at("doc_id").get<std::string>();
    json ops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(40)}, {"width", dimv(40)}, {"height", dimv(20)}}}}}},
        json{{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bore"},
             {"params", {{"style", "simple"}, {"standard", "custom"}, {"diameter", dimv(10)},
                         {"end", "through_all"}}},
             {"refs", {{"face", json{{"of", "face"}, {"side", "top"}}}}}}}},
    });
    const double doc_volume = chudware::doc::doc_apply_ops(did, -1, ops, false)
                                  .value("volume", 0.0);
    REQUIRE(doc_volume > 0.0);

    chudware::doc::doc_save(did, out.string());
    REQUIRE(fs::exists(out));

    // The entry-ordering rule (contracts/stepplus.md §1): thumbnail FIRST and STORED so a
    // shell previewer reads it cheaply. A new member must not displace it.
    const std::vector<ZipEntry> entries = container_entries(out);
    REQUIRE(!entries.empty());
    CHECK(entries.front().name == "thumbnail.png");
    CHECK(entries.front().stored);

    const std::string bytes = geometry_step_of(out);
    REQUIRE_FALSE(bytes.empty());
    CHECK(bytes.rfind("ISO-10303-21;", 0) == 0);                       // a STEP file
    CHECK(bytes.find("AUTOMOTIVE_DESIGN") != std::string::npos);       // AP214, per contract

    const std::vector<TopoDS_Shape> solids = reimport_geometry_step(bytes, scratch);
    CHECK(solids.size() == 1);
    CHECK(total_volume(solids) == doctest::Approx(doc_volume).epsilon(0.001));

    fs::remove(out); fs::remove(scratch);
}

// --- ... and an ASSEMBLY container carries the FLATTENED placed bodies. -----------------
// An assembly doc has no features of its own, so this can only work off the solved
// component poses — the same gather_export_shapes path every other writer uses.
TEST_CASE("doc_save embeds geometry.step for an assembly as flattened placed bodies") {
    fs::path a = tmp("g.step"), b = tmp("h.step");
    const fs::path out = tmp("asm_geom.step+");
    const fs::path scratch = tmp("asm_geom_extract.step");
    fs::remove(out);
    const std::string did = make_two_part_assembly(a, b);

    chudware::doc::doc_save(did, out.string());
    REQUIRE(fs::exists(out));

    const std::string bytes = geometry_step_of(out);
    REQUIRE_FALSE(bytes.empty());
    const std::vector<TopoDS_Shape> solids = reimport_geometry_step(bytes, scratch);
    CHECK(solids.size() == 2);                                  // both components, flattened
    CHECK(total_volume(solids) == doctest::Approx(2000.0).epsilon(0.001));  // 2 x 10mm cube

    fs::remove(a); fs::remove(b); fs::remove(out); fs::remove(scratch);
}

// --- A part placed several times is written once and placed per occurrence. -------------
// 1000 components of three parts used to write 1000 solids' worth of geometry (71 MB). The
// reader must still recover every placed solid, where it sits.
TEST_CASE("an assembly's geometry.step writes a repeated part once and places it") {
    const fs::path part = tmp("repeat.step");
    const fs::path out = tmp("asm_repeat.step+");
    const fs::path scratch = tmp("asm_repeat_extract.step");
    fs::remove(out);
    // Off-centre and with three different edge lengths, so a wrong rotation moves the box.
    chudware::doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 30.0, 20.0, 10.0).Shape()},
                              part.string(), "step");
    const std::string did = chudware::doc::doc_new("assembly", "asm_repeat").at("doc_id");
    const json source = {{"path", part.string()}};
    chudware::doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", source}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", source}, {"fixed", true},
         {"transform", {1, 0, 0, 100, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}},
        // Quarter turn about Z, then moved: x' = -y + 0, y' = x + 200, z' = z + 50.
        {{"op", "asm_insert_component"}, {"source", source}, {"fixed", true},
         {"transform", {0, -1, 0, 0, 1, 0, 0, 200, 0, 0, 1, 50, 0, 0, 0, 1}}},
    }), false);
    chudware::doc::doc_save(did, out.string());

    const std::string bytes = geometry_step_of(out);
    REQUIRE_FALSE(bytes.empty());
    auto count = [&](const char* entity) {
        std::size_t n = 0;
        for (std::size_t at = bytes.find(entity); at != std::string::npos;
             at = bytes.find(entity, at + 1)) ++n;
        return n;
    };
    CHECK(count("MANIFOLD_SOLID_BREP(") == 1);            // the geometry, once
    CHECK(count("NEXT_ASSEMBLY_USAGE_OCCURRENCE(") == 3); // and three placements of it
    CHECK(bytes.find("AUTOMOTIVE_DESIGN") != std::string::npos);

    const std::vector<TopoDS_Shape> solids = reimport_geometry_step(bytes, scratch);
    REQUIRE(solids.size() == 3);
    CHECK(total_volume(solids) == doctest::Approx(3 * 6000.0).epsilon(0.001));
    const double expected[3][6] = {{0, 0, 0, 30, 20, 10},
                                   {100, 0, 0, 130, 20, 10},
                                   {-20, 200, 50, 0, 230, 60}};
    for (const auto& want : expected) {
        bool found = false;
        for (const TopoDS_Shape& solid : solids) {
            Bnd_Box box;
            BRepBndLib::AddOptimal(solid, box, false, false);
            double lo[3], hi[3];
            box.Get(lo[0], lo[1], lo[2], hi[0], hi[1], hi[2]);
            bool same = true;
            for (int i = 0; i < 3; ++i)
                same = same && std::abs(lo[i] - want[i]) < 1e-6 &&
                       std::abs(hi[i] - want[i + 3]) < 1e-6;
            found = found || same;
        }
        CHECK_MESSAGE(found, "no solid at ", want[0], ",", want[1], ",", want[2]);
    }

    // The display cache holds the mesh once too, and the file reopens from it.
    std::size_t prototypes = 0, instances = 0, plain = 0;
    for (const ZipEntry& e : container_entries(out)) {
        if (e.name != "cache.aicm") continue;
        CHECK(e.stored);
        REQUIRE(e.data.size() >= 12);
        std::uint32_t chunks = 0;
        std::memcpy(&chunks, e.data.data() + 8, 4);
        std::size_t at = 12;
        for (std::uint32_t i = 0; i < chunks; ++i) {
            REQUIRE(at + 12 <= e.data.size());
            std::uint64_t len = 0;
            std::memcpy(&len, e.data.data() + at + 4, 8);
            if (e.data.compare(at, 4, "PROT") == 0) ++prototypes;
            if (e.data.compare(at, 4, "INST") == 0) ++instances;
            if (e.data.compare(at, 4, "BODY") == 0) ++plain;
            at += 12 + static_cast<std::size_t>(len);
        }
        CHECK(at == e.data.size());
    }
    CHECK(prototypes == 1);
    CHECK(instances == 3);
    CHECK(plain == 0);
    chudware::doc::doc_close(did);
    const json reopened = chudware::doc::doc_open(out.string());
    CHECK(reopened.value("cache_hit", false));
    CHECK(reopened.at("tess").at("bodies").size() == 3);
    chudware::doc::doc_close(reopened.at("doc_id").get<std::string>());

    fs::remove(part); fs::remove(out); fs::remove(scratch);
}

// --- A document that has NOT rebuilt successfully must omit the member, not ship stale ---
// bytes: the one omission contracts/stepplus.md §1 allows. An empty part (no features) has
// never rebuilt to any geometry, so its container carries no geometry.step at all.
TEST_CASE("doc_save omits geometry.step when the document has no successful rebuild") {
    const fs::path out = tmp("empty_geom.step+");
    fs::remove(out);
    json nresp = chudware::doc::doc_new("part", "geom_step_empty");
    const std::string did = nresp.at("doc_id").get<std::string>();

    chudware::doc::doc_save(did, out.string());
    REQUIRE(fs::exists(out));
    CHECK(geometry_step_of(out).empty());

    fs::remove(out);
}

TEST_CASE("failed native child is diagnosed but never exported as complete geometry") {
    using namespace chudware::doc;
    const fs::path part = tmp("partial_child.step+");
    const fs::path complete = tmp("partial_child_good_sibling.step+");
    const fs::path nested = tmp("partial_nested.step+");
    const fs::path output = tmp("partial_export.step");
    fs::remove(output);
    save_box_part(part);
    save_box_part(complete);
    json child = stepplus_open(part.string()).doc;
    child["features"].push_back({{"id", "broken_child_feature"}, {"type", "unsupported_feature"},
                                 {"params", json::object()}, {"refs", json::object()}});
    // No solved cache: rebuild the actual authored feature tree, not its old good snapshot.
    stepplus_save(child, part.string(), {});

    const auto [id, initial] = insert_native_source(part);
    const std::string failed_id = initial["id_map"]["$0"].get<std::string>();
    const json response = doc_apply_ops(id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", complete.string()}}}, {"fixed", true}}
    }), false);
    const std::string good_id = response["id_map"]["$0"].get<std::string>();
    REQUIRE(response["rebuild"]["components"].size() == 2);
    CHECK(response["rebuild"]["components"][0]["ok"] == false);
    CHECK(response["rebuild"]["components"][1]["ok"] == true);
    CHECK(response["rebuild"]["complete"] == false);
    const std::string error = response["rebuild"]["components"][0]["error"].get<std::string>();
    CHECK(error.find("broken_child_feature") != std::string::npos);
    const json report = doc_eval_model_integrity(id, json::object());
    CHECK(report["complete"] == false);
    REQUIRE(report["solids"].size() == 1);
    CHECK(report["solids"][0]["component_id"] == good_id);
    CHECK(report["solids"][0]["volume_mm3"].get<double>() == doctest::Approx(1000.0));
    CHECK(report["assembly"]["components"][0]["id"] == failed_id);
    CHECK(report["assembly"]["components"][0]["status"] == "failed");
    CHECK_FALSE(report["source_failures"].empty());

    // The good sibling must not make an incomplete assembly exportable.
    CHECK_THROWS_AS(doc_export_file(id, output.string(), "step", 0.0, 0.0, false, false), OpError);
    CHECK_FALSE(fs::exists(output));
    CHECK_THROWS_AS(doc_export_step(id, output.string()), OpError);
    CHECK_FALSE(fs::exists(output));
    CHECK_THROWS_AS(doc_export_estimate(id, 0.05, 0.35, false), OpError);

    // Saving the authored assembly remains possible for repair, but it must not
    // include a partial geometry.step or become a complete source when nested.
    doc_save(id, nested.string());
    CHECK(geometry_step_of(nested).empty());
    const auto [outer_id, outer_response] = insert_native_source(nested);
    REQUIRE(outer_response["rebuild"]["components"].size() == 1);
    CHECK(outer_response["rebuild"]["components"][0]["ok"] == false);
    CHECK(outer_response["rebuild"]["components"][0]["error"].get<std::string>().find(
              "broken_child_feature") != std::string::npos);
    const json outer_report = doc_eval_model_integrity(outer_id, json::object());
    CHECK(outer_report["complete"] == false);
    REQUIRE(outer_report["solids"].size() == 1);
    CHECK(outer_report["solids"][0]["volume_mm3"].get<double>() == doctest::Approx(1000.0));
    CHECK_THROWS_AS(doc_export_file(outer_id, output.string(), "step", 0.0, 0.0, false, false),
                    OpError);
    CHECK_FALSE(fs::exists(output));

    const std::string target = doc_new("part", "partial_import_target").at("doc_id");
    doc_apply_ops(target, -1, json::array({
        {{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}
        }}}
    }), false);
    const json before = doc_tree(target);
    CHECK_THROWS_AS(doc_import_file(nested.string(), target, false, ""), OpError);
    CHECK(doc_tree(target) == before);
    CHECK(doc_eval_mass(target, 0)["volume_mm3"].get<double>() == doctest::Approx(1000.0));
    doc_close(target);
    doc_close(outer_id);
    doc_close(id);
    fs::remove(part); fs::remove(complete); fs::remove(nested); fs::remove(output);
}

TEST_CASE("nested unresolved mate preserves provisional bodies and prevents clean parent rebuild") {
    using namespace chudware::doc;
    const fs::path part = tmp("unsolved_child_part.step+");
    const fs::path nested = tmp("unsolved_child_assembly.step+");
    const fs::path output = tmp("unsolved_child_export.step");
    fs::remove(output);
    save_box_part(part);
    const auto [child_id, child_response] = insert_native_source(part);
    REQUIRE(child_response["rebuild"]["converged"] == true);
    doc_save(child_id, nested.string());
    json child = stepplus_open(nested.string()).doc;
    const std::string component = child["components"][0]["id"].get<std::string>();
    child["mates"] = json::array({{
        {"id", "unresolved_child_mate"}, {"type", "coincident"},
        {"refs", json::array({
            {{"component", component}, {"selector", {{"kind", "unsupported"}}}},
            {{"component", "missing_component"}, {"selector", {{"kind", "face"}}}}
        })}
    }});
    stepplus_save(child, nested.string(), {});

    const auto [id, response] = insert_native_source(nested);
    CHECK(response["rebuild"]["complete"] == false);
    REQUIRE(response["rebuild"]["components"].size() == 1);
    CHECK(response["rebuild"]["components"][0]["ok"] == false);
    CHECK(response["rebuild"]["components"][0]["error"].get<std::string>().find(
              "unresolved_child_mate") != std::string::npos);
    const json report = doc_eval_model_integrity(id, json::object());
    CHECK(report["complete"] == false);
    CHECK(report["solids"].size() == 1);
    CHECK_FALSE(report["source_failures"].empty());
    CHECK_THROWS_AS(doc_export_file(id, output.string(), "step", 0.0, 0.0, false, false), OpError);
    CHECK_FALSE(fs::exists(output));
    doc_close(id);
    doc_close(child_id);
    fs::remove(part); fs::remove(nested);
}

TEST_CASE("fully rebuilt nested native source remains complete and exports unchanged geometry") {
    using namespace chudware::doc;
    const fs::path part = tmp("complete_child_part.step+");
    const fs::path nested = tmp("complete_child_assembly.step+");
    const fs::path output = tmp("complete_nested_export.step");
    save_box_part(part);
    const auto [child_id, child_response] = insert_native_source(part);
    REQUIRE(child_response["rebuild"]["converged"] == true);
    const std::string child_component = child_response["id_map"]["$0"].get<std::string>();
    const json child_moved = doc_apply_ops(child_id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", child_component}, {"fixed", true},
         {"transform", {1,0,0,30, 0,1,0,4, 0,0,1,5, 0,0,0,1}}}
    }), false);
    REQUIRE(child_moved["rebuild"]["converged"] == true);
    doc_save(child_id, nested.string());
    const auto [id, response] = insert_native_source(nested);
    CHECK(response["rebuild"]["converged"] == true);
    CHECK(response["rebuild"]["components"][0]["ok"] == true);
    const std::string component = response["id_map"]["$0"].get<std::string>();
    const json moved = doc_apply_ops(id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", component}, {"fixed", true},
         {"transform", {1,0,0,7, 0,1,0,12, 0,0,1,3, 0,0,0,1}}}
    }), false);
    REQUIRE(moved["rebuild"]["converged"] == true);
    const json report = doc_eval_model_integrity(id, json::object());
    CHECK(report["complete"] == true);
    CHECK(report["source_failures"].empty());
    REQUIRE(report["solids"].size() == 1);
    const json exported = doc_export_file(id, output.string(), "step", 0.0, 0.0, false, false);
    CHECK(exported["validated"] == true);
    CHECK(exported["expected_solids"] == 1);
    std::vector<TopoDS_Shape> solids;
    for (const auto& body : import_bodies(output.string(), "step")) solids.push_back(body.second);
    CHECK(total_volume(solids) == doctest::Approx(1000.0).epsilon(0.001));
    REQUIRE(solids.size() == 1);
    GProp_GProps properties;
    BRepGProp::VolumeProperties(solids[0], properties);
    const gp_Pnt centroid = properties.CentreOfMass();
    CHECK(centroid.X() == doctest::Approx(37.0));
    CHECK(centroid.Y() == doctest::Approx(16.0));
    CHECK(centroid.Z() == doctest::Approx(8.0));
    doc_close(id);
    doc_close(child_id);
    fs::remove(part); fs::remove(nested); fs::remove(output);
}

TEST_CASE("assembly pattern failure retains earlier instances and reports authored feature") {
    using namespace chudware::doc;
    const fs::path part = tmp("pattern_status_part.step+");
    save_box_part(part);
    json assembly{
        {"schema", "aicad.asm/1"},
        {"components", json::array({{{"id", "seed"}, {"fixed", true},
                                     {"source", {{"path", part.string()}}}}})},
        {"features", json::array({
            {{"id", "valid_pattern"}, {"type", "asm_linear_pattern"},
             {"refs", {{"components", json::array({"seed"})}, {"dir1", "x"}}},
             {"params", {{"count1", 2}, {"spacing1", 20.0}}}},
            {{"id", "broken_pattern"}, {"type", "asm_circular_pattern"},
             {"refs", {{"components", json::array({"seed"})}, {"axis", "z"}}},
             {"params", {{"count", 2}, {"equal_spacing", true}}}}
        })}
    };
    SUBCASE("exception in later pattern") {
        assembly["features"][1]["params"]["equal_spacing"] = "not_a_boolean";
    }
    SUBCASE("unresolved direction instead of exception") {
        assembly["features"][1]["refs"]["axis"] = "missing_axis";
    }
    SUBCASE("missing seed alongside surviving seed") {
        assembly["features"][1]["refs"]["components"] = json::array({"seed", "missing_seed"});
    }
    const AssemblyResult result = compile_assembly(assembly);
    CHECK_FALSE(result.complete);
    REQUIRE(result.feature_status.size() == 2);
    CHECK(result.feature_status[0].ok);
    CHECK_FALSE(result.feature_status[1].ok);
    CHECK(result.feature_status[1].id == "broken_pattern");
    CHECK_FALSE(result.feature_status[1].error.empty());
    REQUIRE(result.bodies.size() >= 2);
    CHECK(result.bodies[0].component_id == "seed");
    CHECK(result.bodies[0].body_id == 1);
    CHECK(result.bodies[1].component_id == "seed#1");
    CHECK(total_volume({placed_world_shape(result.bodies[0]),
                        placed_world_shape(result.bodies[1])}) == doctest::Approx(2000.0));
    fs::remove(part);
}

TEST_CASE("component source replacement changes saved and exported geometry without moving it") {
    using namespace chudware::doc;
    const fs::path a = tmp("source_edit_a.step"), b = tmp("source_edit_b.step");
    const fs::path replacement = tmp("source_edit_replacement.step");
    const fs::path saved = tmp("source_edit.step+"), output = tmp("source_edit_out.step");
    const std::string id = make_two_part_assembly(a, b);
    const json pose = json::array({1, 0, 0, 25, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
    doc_apply_ops(id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", "k2"}, {"fixed", true}, {"transform", pose}}
    }), false);
    REQUIRE(doc_bbox(id)["max"][0].get<double>() == doctest::Approx(85.0));
    export_bodies({
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 20.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(30, 0, 0), 10.0, 10.0, 10.0).Shape()
    }, replacement.string(), "step");
    doc_apply_ops(id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", "k2"},
         {"source", {{"path", replacement.string()}}}}
    }), false);
    CHECK(doc_bbox(id)["max"][0].get<double>() == doctest::Approx(65.0));
    CHECK_THROWS(doc_apply_ops(id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", "k2"}, {"source", 42}}
    }), false));
    CHECK(doc_bbox(id)["max"][0].get<double>() == doctest::Approx(65.0));
    doc_save(id, saved.string());
    doc_close(id);
    const std::string reopened = doc_open(saved.string()).at("doc_id").get<std::string>();
    CHECK(doc_bbox(reopened)["max"][0].get<double>() == doctest::Approx(65.0));
    const json result = doc_export_file(reopened, output.string(), "step", 0.0, 0.0, false, false);
    REQUIRE(result["validated"] == true);
    CHECK(result["expected_solids"] == 3);
    std::vector<TopoDS_Shape> solids;
    for (const auto& named : import_bodies(output.string(), "step"))
        solids.push_back(named.second);
    CHECK(total_volume(solids) == doctest::Approx(4000.0));
    doc_close(reopened);
    for (const fs::path& path : {a, b, replacement, saved, output})
        fs::remove(path);
}

TEST_CASE("nonbinding snapshot preserves live relative sources and unsaved state") {
    using namespace chudware::doc;
    const fs::path directory = tmp("nonbinding_snapshot");
    fs::create_directories(directory / "source");
    fs::create_directories(directory / "recovery");
    const fs::path a = directory / "source/a.step";
    const fs::path b = directory / "source/b.step";
    const fs::path saved = directory / "source/assembly.step+";
    const fs::path snapshot = directory / "recovery/snapshot.step+";
    const std::string id = make_two_part_assembly(a, b);
    doc_save(id, saved.string());
    doc_apply_ops(id, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", "k1"}, {"source", {{"path", "a.step"}}}},
        {{"op", "asm_edit_component"}, {"id", "k2"}, {"source", {{"path", "b.step"}}}}
    }), false);
    const auto live_state = [&]() {
        const json listed = doc_list();
        for (const json& row : listed.at("docs"))
            if (row.at("doc_id") == id) return row;
        return json();
    };
    const json before = live_state();
    const json tree = doc_tree(id).at("tree");
    REQUIRE(before.at("dirty") == true);
    doc_save(id, snapshot.string(), true);
    const json after = live_state();
    CHECK(after.at("path") == before.at("path"));
    CHECK(after.at("dirty") == true);
    CHECK(after.at("revision") == before.at("revision"));
    CHECK(doc_tree(id).at("tree") == tree);
    const std::string recovered = doc_open(snapshot.string()).at("doc_id");
    CHECK(doc_bbox(recovered).at("max").at(0).get<double>() == doctest::Approx(60.0));
    const auto shapes = doc_tessellate_bodies(recovered);
    REQUIRE(shapes.size() == 2);
    doc_close(recovered);
    // A failed snapshot must not clear pending edits or change their base path.
    const fs::path invalid = directory / "recovery/directory.step+";
    fs::create_directories(invalid);
    CHECK_THROWS(doc_save(id, invalid.string(), true));
    CHECK(live_state().at("path") == before.at("path"));
    CHECK(live_state().at("dirty") == true);
    CHECK(doc_tree(id).at("tree") == tree);
    // Ordinary Save still binds and clears dirty, with relative children intact.
    doc_save(id, saved.string());
    CHECK(live_state().at("dirty") == false);
    doc_close(id);
    const std::string reopened = doc_open(saved.string()).at("doc_id");
    CHECK(doc_tessellate_bodies(reopened).size() == 2);
    CHECK(doc_bbox(reopened).at("max").at(0).get<double>() == doctest::Approx(60.0));
    doc_close(reopened);
    fs::remove_all(directory);
}

TEST_CASE("UTF-8 paths survive native links, export checks and STEP provenance") {
    using namespace chudware::doc;
    using native_policy::path_utf8;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = tmp("export_utf8_" + std::to_string(stamp));
    const auto folder = root / fs::u8path("Café Ω 工装 #2");
    const auto part = folder / fs::u8path("板 Ø5.step+");
    const auto assembly = folder / fs::u8path("組立.step+");
    const auto step = folder / fs::u8path("検査 Ø5.step");
    const auto obj = folder / fs::u8path("検査 Ø5.obj");
    REQUIRE(fs::create_directories(folder));
    save_box_part(part);
    const auto [id, response] = insert_native_source(part);
    REQUIRE_MESSAGE(doc_tessellate_bodies(id).size() == 1, response.dump());
    doc_save(id, path_utf8(assembly));
    CHECK(doc_find_open_by_path(path_utf8(assembly)) == id);
    REQUIRE(doc_close(id));

    const auto reopened = doc_open(path_utf8(assembly)).at("doc_id").get<std::string>();
    REQUIRE(doc_tessellate_bodies(reopened).size() == 1);
    const auto report = doc_export_file(reopened, path_utf8(step), "step");
    REQUIRE(report.at("validated") == true);
    CHECK(fs::u8path(report.at("path").get<std::string>()) == step);
    CHECK(report.at("bytes").get<std::uintmax_t>() == fs::file_size(step));
    const auto provenance = read_step_provenance(path_utf8(step));
    REQUIRE(provenance);
    CHECK(fs::u8path(provenance->source) == fs::absolute(assembly).lexically_normal());
    const auto mesh = doc_export_file(reopened, path_utf8(obj), "obj");
    CHECK(mesh.at("bytes").get<std::uintmax_t>() == fs::file_size(obj));
    REQUIRE(doc_close(reopened));

    const auto imported = doc_import_file(path_utf8(step), "", false, "");
    CHECK_FALSE(imported.contains("stale_export"));
    const auto restored = imported.at("doc_id").get<std::string>();
    REQUIRE(doc_tessellate_bodies(restored).size() == 1);
    REQUIRE(doc_close(restored));
    const auto solids = import_bodies(path_utf8(step), "step");
    REQUIRE(solids.size() == 1);
    CHECK(total_volume({solids[0].second}) == doctest::Approx(1000.0));
    for (const auto& file : {part, assembly, step, obj}) remove_cache_source(file);
    // Encoding the parent directory twice used to leave a garbled sibling.
    REQUIRE(fs::remove(folder));
    REQUIRE(fs::remove(root));
}

TEST_CASE("nested load cache follows changed descendant geometry and appearance") {
    using namespace chudware::doc;
    const fs::path part = tmp("cache_descendant_part.step+");
    const fs::path nested = tmp("cache_descendant_assembly.step+");
    save_box_part(part);
    auto source = stepplus_open(part.string()).doc;
    source["appearances"]["b1"] = {0.8, 0.1, 0.2};
    stepplus_save(source, part.string(), {});
    json child{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "leaf"}, {"fixed", true}, {"source", {{"path", part.string()}}}}
    })}};
    stepplus_save(child, nested.string(), {});
    const auto parent_time = fs::last_write_time(nested);
    const auto part_time = fs::last_write_time(part);
    json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "left"}, {"fixed", true}, {"source", {{"path", nested.string()}}}},
        {{"id", "right"}, {"fixed", true}, {"source", {{"path", nested.string()}}},
         {"transform", {1,0,0,100, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
    })}};
    const auto fingerprints = asm_component_fingerprints(root, {});
    for (int warm = 0; warm < 2; ++warm) {
        const auto built = compile_assembly(root);
        REQUIRE(built.converged);
        REQUIRE(built.bodies.size() == 2);
        CHECK(total_volume({placed_world_shape(built.bodies[0]),
                            placed_world_shape(built.bodies[1])}) == doctest::Approx(2000));
        CHECK(built.bodies[1].transform[3] == doctest::Approx(100));
        REQUIRE_FALSE(built.bodies[0].appearance_regions.empty());
        CHECK(built.bodies[0].appearance_regions[0].color[0] == doctest::Approx(0.8));
    }
    source["features"][0]["params"]["length"] = 20.0;
    source["appearances"]["b1"] = {0.2, 0.1, 0.8};
    stepplus_save(source, part.string(), {});
    // Keep the containing assembly unchanged, and use a one-tick child timestamp
    // delta to catch the old lossy double-converted mtime identity.
    fs::last_write_time(part, part_time + fs::file_time_type::duration(1));
    CHECK(fs::last_write_time(nested) == parent_time);
    CHECK_FALSE(asm_fingerprints_match(root, {}, fingerprints));
    const auto changed = compile_assembly(root);
    REQUIRE(changed.converged);
    REQUIRE(changed.bodies.size() == 2);
    CHECK(total_volume({placed_world_shape(changed.bodies[0]),
                        placed_world_shape(changed.bodies[1])}) == doctest::Approx(4000));
    CHECK(changed.bodies[1].transform[3] == doctest::Approx(100));
    REQUIRE_FALSE(changed.bodies[0].appearance_regions.empty());
    CHECK(changed.bodies[0].appearance_regions[0].color[0] == doctest::Approx(0.2));
    remove_cache_source(part);
    remove_cache_source(nested);
}

TEST_CASE("parallel cyclic native roots report failure and recover after descendant repair") {
    using namespace chudware::doc;
    const fs::path part = tmp("cache_cycle_part.step+");
    const fs::path a = tmp("cache_cycle_a.step+"), b = tmp("cache_cycle_b.step+");
    save_box_part(part);
    const auto component = [](const char* id, const fs::path& path) {
        return json{{"id", id}, {"fixed", true}, {"source", {{"path", path.string()}}}};
    };
    const json left{{"schema", "aicad.asm/1"}, {"components", json::array({
        component("leaf", part), component("other", b)
    })}};
    json right{{"schema", "aicad.asm/1"}, {"components", json::array({
        component("leaf", part), component("other", a)
    })}};
    stepplus_save(left, a.string(), {});
    stepplus_save(right, b.string(), {});
    const json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        component("a", a), component("b", b)
    })}};
    for (int warm = 0; warm < 2; ++warm) {
        const auto broken = compile_assembly(root);
        CHECK_FALSE(broken.complete);
        REQUIRE(broken.component_status.size() == 2);
        for (const auto& status : broken.component_status) {
            CHECK_FALSE(status.ok);
            REQUIRE(status.error.has_value());
            CHECK(status.error->find("cyclic component reference") != std::string::npos);
        }
    }
    right["components"].erase(1);
    stepplus_save(right, b.string(), {});
    const auto repaired = compile_assembly(root);
    REQUIRE(repaired.converged);
    REQUIRE(repaired.bodies.size() == 2);
    CHECK(total_volume({placed_world_shape(repaired.bodies[0]),
                        placed_world_shape(repaired.bodies[1])}) == doctest::Approx(3000));
    fs::remove(part); fs::remove(a); fs::remove(b);
}

TEST_CASE("nested legacy import invalidates cached geometry when only external source changes") {
    using namespace chudware::doc;
    const fs::path neutral = tmp("cache_legacy_source.brep");
    const fs::path part = tmp("cache_legacy_part.step+");
    const fs::path nested = tmp("cache_legacy_assembly.step+");
    const auto box = BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape();
    export_bodies({box}, neutral.string(), "brep");
    json source{{"schema", "aicad.part/1"}, {"features", json::array({
        {{"id", "imported"}, {"type", "import"},
         {"params", {{"source_path", neutral.string()}, {"format", "brep"}}}}
    })}};
    SUBCASE("unconfigured file-backed import") {}
    SUBCASE("active configuration overrides embedded provenance with a file source") {
        source["features"][0]["params"]["embedded_brep"] = "unused embedded provenance";
        source["features"][0]["params"]["source_path"] = "unused original path";
        source["configurations"] = json::array({{
            {"name", "FileSource"}, {"param_overrides", {
                {"imported.embedded_brep", ""}, {"imported.source_path", neutral.string()}
            }}
        }});
        source["active_configuration"] = "FileSource";
    }
    const json header{{"engine", stepplus_cache_engine_key()},
                      {"doc_hash", stepplus_doc_hash(source)}, {"solved", true}};
    stepplus_save(source, part.string(), {{"cache.json", header.dump()},
                                          {"cache.brep", brep_cache_encode({box})}});
    const json child{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "leaf"}, {"fixed", true}, {"source", {{"path", part.string()}}}}
    })}};
    stepplus_save(child, nested.string(), {});
    const json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "nested"}, {"fixed", true}, {"source", {{"path", nested.string()}}}}
    })}};
    const auto before = compile_assembly(root);
    REQUIRE(before.converged);
    REQUIRE(before.bodies.size() == 1);
    CHECK(total_volume({placed_world_shape(before.bodies[0])}) == doctest::Approx(1000));
    const auto fingerprints = asm_component_fingerprints(root, {});
    const auto source_time = fs::last_write_time(neutral);
    export_bodies({BRepPrimAPI_MakeBox(20.0, 10.0, 10.0).Shape()}, neutral.string(), "brep");
    fs::last_write_time(neutral, source_time + fs::file_time_type::duration(1));
    CHECK_FALSE(asm_fingerprints_match(root, {}, fingerprints));
    const auto after = compile_assembly(root);
    REQUIRE(after.converged);
    REQUIRE(after.bodies.size() == 1);
    CHECK(total_volume({placed_world_shape(after.bodies[0])}) == doctest::Approx(2000));
    fs::remove(neutral); fs::remove(part); fs::remove(nested);
}

TEST_CASE("an assembly of many files notices a change to any one of them") {
    using namespace chudware::doc;
    const fs::path directory = tmp("many_sources");
    fs::create_directories(directory);
    struct RemoveDirectory {
        fs::path path;
        ~RemoveDirectory() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{directory};
    json components = json::array();
    std::vector<fs::path> parts;
    for (int i = 0; i < 40; ++i) {
        parts.push_back(directory / ("part" + std::to_string(i) + ".step+"));
        save_box_part(parts.back());
    }
    // Every part twice, a component without a source and a file that does not exist.
    for (int i = 0; i < 80; ++i)
        components.push_back({{"id", "c" + std::to_string(i)},
                              {"source", {{"path", parts[i % 40].filename().string()}}}});
    components.push_back({{"id", "none"}});
    components.push_back({{"id", "gone"}, {"source", {{"path", "gone.step+"}}}});
    const json root{{"schema", "aicad.asm/1"}, {"components", components}};
    const std::string base = directory.string();
    const auto rows = asm_component_fingerprints(root, base);
    REQUIRE(rows.size() == 82);
    for (int i = 0; i < 80; ++i) {
        CHECK(rows[i]["path"] == parts[i % 40].filename().string());
        CHECK(rows[i]["size"].get<std::uint64_t>() == fs::file_size(parts[i % 40]));
        CHECK(rows[i].contains("doc_hash"));
    }
    CHECK(rows[80]["path"] == "");
    CHECK(rows[81]["path"] == "gone.step+");
    CHECK(rows[81]["size"] == 0);
    CHECK_FALSE(rows[81].contains("doc_hash"));
    for (const int i : {0, 17, 39}) {
        CHECK(asm_fingerprints_match(root, base, rows));
        const auto original = stepplus_open(parts[i].string()).doc;
        auto changed = original;
        changed["features"][0]["params"]["length"] = 21.0 + i;
        stepplus_save(changed, parts[i].string(), {});
        CHECK_FALSE(asm_fingerprints_match(root, base, rows));
        stepplus_save(original, parts[i].string(), {});
    }
    save_box_part(directory / "gone.step+");
    CHECK_FALSE(asm_fingerprints_match(root, base, rows));
}

TEST_CASE("linked native assemblies fingerprint each relative source directory") {
    using namespace chudware::doc;
    const fs::path directory = tmp("cache_symlink_context");
    fs::create_directories(directory / "left");
    fs::create_directories(directory / "right");
    struct RemoveDirectory {
        fs::path path;
        ~RemoveDirectory() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{directory};
    const fs::path shared = directory / "shared.step+";
    const fs::path container = directory / "container.step+";
    const json shared_doc{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "part"}, {"fixed", true}, {"source", {{"path", "part.step+"}}}}
    })}};
    stepplus_save(shared_doc, shared.string(), {});
    for (const auto* side : {"left", "right"}) {
        std::error_code ec;
        const auto alias = directory / side / "sub.step+";
        fs::create_symlink(shared, alias, ec);
#ifdef _WIN32
        // A standard Windows account may lack symlink privileges. Keep one
        // backing file and exercise both relative source directories anyway.
        if (ec) fs::create_hard_link(shared, alias, ec);
#endif
        REQUIRE_MESSAGE(!ec, ec.message());
        REQUIRE(fs::equivalent(shared, alias));
        save_box_part(directory / side / "part.step+");
    }
    const json child{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "left"}, {"fixed", true}, {"source", {{"path", "left/sub.step+"}}}},
        {{"id", "right"}, {"fixed", true}, {"source", {{"path", "right/sub.step+"}}}}
    })}};
    stepplus_save(child, container.string(), {});
    const json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "nested"}, {"fixed", true}, {"source", {{"path", container.string()}}}}
    })}};
    const auto before = compile_assembly(root);
    REQUIRE(before.converged);
    REQUIRE(before.bodies.size() == 1);
    CHECK(total_volume({placed_world_shape(before.bodies[0])}) == doctest::Approx(2000));
    const auto fingerprints = asm_component_fingerprints(root, {});
    const auto right = directory / "right/part.step+";
    auto updated = stepplus_open(right.string()).doc;
    updated["features"][0]["params"]["length"] = 20.0;
    stepplus_save(updated, right.string(), {});
    CHECK_FALSE(asm_fingerprints_match(root, {}, fingerprints));
    const auto after = compile_assembly(root);
    REQUIRE(after.converged);
    REQUIRE(after.bodies.size() == 1);
    CHECK(total_volume({placed_world_shape(after.bodies[0])}) == doctest::Approx(3000));
}

TEST_CASE("component geometry mode preserves curved display across compile cache mode switches") {
    using namespace chudware::doc;
    const json source{{"schema", "aicad.part/1"}, {"features", json::array({
        {{"id", "cyl"}, {"type", "cylinder"},
         {"params", {{"radius", 5.0}, {"height", 30.0}}}}
    })}};
    const auto cache = make_compile_cache();
    const auto displayed = compile_document(source, json::object(), cache.get());
    REQUIRE(displayed.ok);
    REQUIRE(displayed.shapes.size() == 1);
    const auto component = compile_document(source, json::object(), cache.get(),
                                             ::geom::DisplayQuality::Fine, false);
    REQUIRE(component.ok);
    REQUIRE(component.shapes.size() == 1);
    const auto deflections = ::geom::display_deflections(
        ::geom::DisplayQuality::Fine, component.shapes[0]);
    const float color[3] = {0.71f, 0.76f, 0.82f};
    const auto extracted = ::geom::tessellate_body(
        component.shapes[0], 1, "cyl", color, deflections.lin, deflections.ang);
    // A component consumer extracts exactly the standalone part's curved display,
    // even though the component compile did not allocate a serialized part packet.
    CHECK(aicm::write_aicm({extracted}) == displayed.aicm);
    const auto displayed_again = compile_document(source, json::object(), cache.get());
    REQUIRE(displayed_again.ok);
    CHECK(displayed_again.aicm == displayed.aicm);
    CHECK(displayed_again.owner_map == displayed.owner_map);
}

TEST_CASE("a STEP export carries its native source and imports as stale once the source changes") {
    // An agent asked for "the latest STLs" converted a folder of STEP exports that were days
    // older than the native parts; nothing in the STEP said which part revision it held.
    using namespace chudware::doc;
    const fs::path dir = tmp("provenance");
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path part_path = dir / "it's a part.step+";  // quote + space survive encoding
    const fs::path step_path = dir / "export" / "part.step";
    const std::string part = doc_new("part", "ProvenancePart").at("doc_id");
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Base"},
            {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0},
                        {"centered", false}}}}}}}), false);
    doc_save(part, part_path.string());
    doc_export_file(part, step_path.string(), "step");

    const auto provenance = read_step_provenance(step_path.string());
    REQUIRE(provenance);
    CHECK(fs::path(provenance->source) == fs::absolute(part_path).lexically_normal());
    CHECK(provenance->doc_hash == stepplus_doc_hash(stepplus_read_document(part_path.string())));
    // The file goes to other people: it names the source relative to itself, never the folders above.
    std::ifstream written(step_path, std::ios::binary);
    std::string text, line;
    while (std::getline(written, line)) text += line.substr(0, line.find('\r'));  // the writer wraps lines
    CHECK(text.find("chudware-export:source=../it%27s a part.step%2B") != std::string::npos);
    CHECK(text.find(dir.filename().string()) == std::string::npos);
    written.close();

    // Current export: no stale flag.
    const json fresh = doc_import_file(step_path.string(), "", false, "");
    CHECK_FALSE(fresh.contains("stale_export"));
    doc_close(fresh.at("doc_id"));

    // The part changes after the export: importing the old STEP says so, and so does a
    // deliverable exported from that import.
    const std::string base = doc_tree(part).at("tree").at("features").at(0).at("id");
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", base}, {"params", {{"height", 25.0}}}}}), false);
    doc_save(part, part_path.string());
    const json stale = doc_import_file(step_path.string(), "", false, "");
    REQUIRE(stale.contains("stale_export"));
    CHECK(fs::path(stale["stale_export"].at("source").get<std::string>()) ==
          fs::absolute(part_path).lexically_normal());
    const json stl = doc_export_file(stale.at("doc_id"), (dir / "part.stl").string(), "stl");
    REQUIRE(stl.contains("stale_sources"));
    CHECK(stl["stale_sources"].size() == 1);
    CHECK(stl.at("warnings").size() == 1);
    doc_close(stale.at("doc_id"));

    // A STEP written without a native source (any foreign file) carries no provenance.
    export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()}, (dir / "foreign.step").string(),
                  "step");
    CHECK_FALSE(read_step_provenance((dir / "foreign.step").string()));
    doc_close(part);
    fs::remove_all(dir);
}

TEST_CASE("an assembly STEP export goes stale when a component part is edited") {
    // The assembly's own tree does not change when a component is edited and saved, so its
    // export hash folds in each component source.
    using namespace chudware::doc;
    const fs::path dir = tmp("provenance_asm");
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path part_path = dir / "bracket.step+";
    const fs::path asm_path = dir / "top.step+";
    const fs::path step_path = dir / "top.step";
    const std::string part = doc_new("part", "Bracket").at("doc_id");
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Base"},
            {"params", {{"length", 30.0}, {"width", 20.0}, {"height", 10.0},
                        {"centered", false}}}}}}}), false);
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "Top").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}}}), false);
    doc_save(assembly, asm_path.string());
    doc_export_file(assembly, step_path.string(), "step");
    const json fresh = doc_import_file(step_path.string(), "", false, "");
    CHECK_FALSE(fresh.contains("stale_export"));
    doc_close(fresh.at("doc_id"));

    const std::string base = doc_tree(part).at("tree").at("features").at(0).at("id");
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", base}, {"params", {{"height", 14.0}}}}}), false);
    doc_save(part, part_path.string());
    const json stale = doc_import_file(step_path.string(), "", false, "");
    REQUIRE(stale.contains("stale_export"));
    CHECK(fs::path(stale["stale_export"].at("source").get<std::string>()) ==
          fs::absolute(asm_path).lexically_normal());
    doc_close(stale.at("doc_id"));
    doc_close(assembly);
    doc_close(part);
    fs::remove_all(dir);
}

TEST_CASE("an STL export meshes through a sub-10 nm boolean step far from the origin") {
    // A 1e-6 mm step left by a boolean at x = 500 (a real cover part had a 3e-6 mm edge):
    // BRepMesh gives the faces beside it different boundary nodes, so the STL was refused
    // as not closed though the B-rep is. Mesh exports tessellate without such edges.
    const TopoDS_Shape fused = BRepAlgoAPI_Fuse(
        BRepPrimAPI_MakeBox(gp_Pnt(500, 0, 0), 10.0, 10.0, 10.0).Shape(),
        BRepPrimAPI_MakeBox(gp_Pnt(505, 0, 0), 10.0, 10.0, 10.0 + 1e-6).Shape()).Shape();
    const fs::path out = tmp("micro_step.stl");
    chudware::doc::TessOptions tess;
    tess.lin_deflection = 0.02;
    tess.ang_deflection = 0.1;
    CHECK_NOTHROW(chudware::doc::export_bodies({fused}, out.string(), "stl", tess));
    CHECK(fs::file_size(out) > 84);
    fs::remove(out);
}

TEST_CASE("a fused cable keeps its volume through STEP export and the saved geometry.step") {
    // The sphere at the ninth corner read back as a whole sphere: 3888 mm3 became -3457 mm3,
    // in a solid BRepCheck still called valid.
    const std::vector<gp_Pnt> path = {
        {-41.48, -55.5, 42.7}, {-41.48, -55.6, 55}, {-34, -60, 66.6}, {36, -59.9, 66.5},
        {50, -55, 57}, {104, -23, -13}, {120, -21.6, -20.5}, {215, -21.6, -21.5},
        {232, -13, -29.05}, {243, -3, -32.05}, {257, 0, -32.55}};
    auto volume = [](const TopoDS_Shape& s) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(s, props);
        return props.Mass();
    };
    CHECK(chudware::doc::step_unit(BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()).pcurves);
    const fs::path out = tmp("cable.step");
    // The order of the fuses decides which edges a patch gets, and with it what the reader does.
    for (const bool spheres_last : {false, true}) {
        for (std::size_t corners = 8; corners <= path.size(); ++corners) {
            CAPTURE(spheres_last);
            CAPTURE(corners);
            std::vector<TopoDS_Shape> runs, joints;
            for (std::size_t i = 0; i + 1 < corners; ++i) {
                const gp_Ax2 axis(path[i], gp_Dir(gp_Vec(path[i], path[i + 1])));
                (spheres_last ? runs : joints)
                    .push_back(BRepPrimAPI_MakeCylinder(axis, 1.9, path[i].Distance(path[i + 1]))
                                   .Shape());
                if (i + 2 < corners)
                    joints.push_back(BRepPrimAPI_MakeSphere(path[i + 1], 2.05).Shape());
            }
            runs.insert(runs.end(), joints.begin(), joints.end());
            TopoDS_Shape cable = runs.front();
            for (std::size_t i = 1; i < runs.size(); ++i)
                cable = BRepAlgoAPI_Fuse(cable, runs[i]).Shape();
            gp_Trsf placement;  // as an assembly component
            placement.SetRotation(gp_Ax1(gp_Pnt(3, 4, 5), gp_Dir(1, 2, 3)), 0.7);
            for (const TopoDS_Shape& body : {cable, cable.Moved(TopLoc_Location(placement))}) {
                const double expected = volume(body);
                REQUIRE(expected > 3600.0);
                CHECK(chudware::doc::step_unit(body).pcurves);

                chudware::doc::export_bodies({body}, out.string(), "step");
                auto back = chudware::doc::import_bodies(out.string(), "step");
                REQUIRE(back.size() == 1);
                CHECK(volume(back[0].second) == doctest::Approx(expected).epsilon(1e-3));

                std::ofstream(out, std::ios::binary)
                    << chudware::doc::stepplus_geometry_step_bytes({body});
                back = chudware::doc::import_bodies(out.string(), "step");
                REQUIRE(back.size() == 1);
                CHECK(volume(back[0].second) == doctest::Approx(expected).epsilon(1e-3));
                CHECK(volume(body) == doctest::Approx(expected));
            }
            // Both placements in one file: the second copy reuses what was decided for the first.
            const std::vector<TopoDS_Shape> pair = {cable, cable.Moved(TopLoc_Location(placement))};
            const double expected = volume(cable);
            chudware::doc::export_bodies(pair, out.string(), "step");
            auto both = chudware::doc::import_bodies(out.string(), "step");
            REQUIRE(both.size() == 2);
            for (const auto& body : both)
                CHECK(volume(body.second) == doctest::Approx(expected).epsilon(1e-3));
            std::ofstream(out, std::ios::binary) << chudware::doc::stepplus_geometry_step_bytes(pair);
            both = chudware::doc::import_bodies(out.string(), "step");
            REQUIRE(both.size() == 2);
            for (const auto& body : both)
                CHECK(volume(body.second) == doctest::Approx(expected).epsilon(1e-3));
        }
    }
    fs::remove(out);
}

TEST_CASE("DXF import: counts taken from the file never index past what the file holds") {
    auto read = [](const std::string& entities) {
        const fs::path in = tmp("hostile.dxf");
        std::ofstream(in, std::ios::binary)
            << "0\nSECTION\n2\nENTITIES\n" << entities << "0\nENDSEC\n0\nEOF\n";
        try {
            chudware::doc::import_bodies(in.string(), "dxf");
        } catch (const std::exception&) {
            // nothing usable in the file: a refusal is the right answer
        }
        fs::remove(in);
    };
    // A spline with four X values, no Y values and a matching knot count.
    std::string spline = "0\nSPLINE\n8\n0\n71\n3\n";
    for (int i = 0; i < 4; ++i) spline += "10\n" + std::to_string(i) + "\n";
    for (int i = 0; i < 8; ++i) spline += std::string("40\n") + (i < 4 ? "0" : "1") + "\n";
    read(spline);
    // A polygon mesh whose M x N wraps to zero in 64 bits, and in 32 bits, with one vertex.
    for (const char* mn : {"71\n8589934592\n72\n2147483648\n", "71\n65536\n72\n65536\n"})
        read(std::string("0\nPOLYLINE\n8\n0\n66\n1\n70\n16\n") + mn +
             "0\nVERTEX\n8\n0\n10\n0\n20\n0\n30\n0\n70\n64\n0\nSEQEND\n");
}
