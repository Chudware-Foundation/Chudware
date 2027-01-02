// Task 04: per-body appearance (set_appearance op + AICM bake). The C++ core had never ported the
// set_appearance op (apply_one_op threw "unsupported"), and the tessellation paths ignored
// doc["appearances"] — so a body's colour/material couldn't be set by the copilot/MCP and wouldn't
// render. This exercises the now-ported op end to end: the op writes the contracted doc field, and
// both tessellation paths (compile AICM via the apply-ops tess metadata + doc_tessellate_bodies)
// bake the colour + RealView material onto the body.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <atomic>
#include <future>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <miniz.h>
#include <nlohmann/json.hpp>
#include <Standard_Version.hxx>
#include <BRepGProp.hxx>
#include <GProp_GProps.hxx>

#include "doc/session.h"
#include "doc/drawing_session.h"
#include "doc/stepplus.h"
#include "doc/document.h"
#include "doc/assembly.h"
#include "materials/materials.h"
#include "aicm_loader.h"  // host loader (host/src/render on the include path)
#include "geom/aicm.h"
#include "geom/dress.h"
#include "environment_test_support.h"

using json = nlohmann::json;
using doctest::Approx;

namespace {

// The persistent assembly cache (doc/asm_disk_cache) is keyed by content, and these tests
// build the same documents on every run, so a store left by an earlier run answers the
// cold loads they check. Each run gets a private, empty store.
struct PrivateAssemblyCache {
    std::filesystem::path dir = std::filesystem::temp_directory_path() /
        ("chudware_appearance_asm_cache_" +
         std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
    PrivateAssemblyCache() {
        chudware::test::setEnvironment("CHUDWARE_ASM_CACHE_DIR", dir.string().c_str());
    }
    ~PrivateAssemblyCache() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
} private_assembly_cache;

std::string make_box_doc() {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    json nr = doc_new("part", "AppearanceTest");
    std::string id = nr.at("doc_id").get<std::string>();
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    json ops = json::array({
        json{{"op", "add_feature"},
             {"feature", {{"type", "box"}, {"name", "Block"},
                          {"params", {{"length", dimv(40)}, {"width", dimv(24)},
                                      {"height", dimv(12)}}}}}},
    });
    json resp = doc_apply_ops(id, -1, ops, false);
    REQUIRE(resp.value("volume", 0.0) == Approx(40.0 * 24.0 * 12.0));
    return id;
}

// Apply one set_appearance op and return the full ops-response (carries tree + tess).
json set_appearance(const std::string& id, const json& op_extra) {
    json op = json{{"op", "set_appearance"}, {"id", "b1"}};
    op.update(op_extra);
    return chudware::doc::doc_apply_ops(id, -1, json::array({op}), false);
}

struct AppearanceFiles {
    std::filesystem::path dir;
    // Document ids restart in every process: the run's own clock keeps concurrent runs of
    // this suite from writing and removing each other's files.
    explicit AppearanceFiles(const std::string& id)
        : dir(std::filesystem::temp_directory_path() /
              ("chudware_appearance_" + id + "-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        std::filesystem::create_directories(dir);
    }
    ~AppearanceFiles() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

aicm::AppearanceRegion face_appearance(const aicm::AicmBody& body, uint32_t face_id) {
    for (const auto& region : body.appearance_regions)
        if (face_id >= region.first_face && face_id - region.first_face < region.face_count)
            return region;
    aicm::AppearanceRegion appearance;
    for (int k = 0; k < 3; ++k) appearance.color[k] = body.color[k];
    appearance.metallic = body.metallic;
    appearance.roughness = body.roughness;
    return appearance;
}

void check_face_appearance(const aicm::AicmBody& body, uint32_t face_id,
                           const aicm::AicmBody& expected) {
    const auto appearance = face_appearance(body, face_id);
    for (int k = 0; k < 3; ++k) CHECK(appearance.color[k] == Approx(expected.color[k]));
    CHECK(appearance.metallic == Approx(expected.metallic));
    CHECK(appearance.roughness == Approx(expected.roughness));
}
}  // namespace

TEST_CASE("view metrics preserve every camera and visual measurement within the solver thread budget") {
    using namespace chudware::doc;
    struct ThreadBudgetGuard {
        const char* previous = std::getenv("CHUDWARE_SIM_THREADS");
        const bool had_previous = previous != nullptr;
        const std::string saved = previous ? previous : "";
        ~ThreadBudgetGuard() {
            chudware::test::setOrUnsetEnvironment(
                "CHUDWARE_SIM_THREADS", had_previous ? saved.c_str() : nullptr);
        }
    } thread_budget;
    const auto id = make_box_doc();
    struct DocumentGuard {
        const std::string& id;
        ~DocumentGuard() { doc_close(id); }
    } document{id};
    json cameras = json::array();
    for (int i = 0; i < 24; ++i) {
        const double angle = 2.0 * std::acos(-1.0) * i / 24;
        cameras.push_back({
            {"projection", "perspective"},
            {"position", {120.0 * std::cos(angle), 120.0 * std::sin(angle), 100.0}},
            {"target", {0.0, 0.0, 0.0}}, {"up", {0.0, 0.0, 1.0}},
            {"vertical_fov_deg", 30.0}, {"near", 1.0}, {"far", 1000.0}});
    }
    const json request{{"doc_id", id}, {"cameras", cameras}, {"width", 128}, {"height", 96}};
    REQUIRE(chudware::test::setEnvironment("CHUDWARE_SIM_THREADS", "1") == 0);
    const auto serial = doc_view_metrics(request);
    REQUIRE_MESSAGE(serial.value("ok", false), serial.dump());
    REQUIRE(serial.at("views").size() == cameras.size());
    for (const auto& view : serial.at("views")) {
        CHECK(view.at("fg_px").get<int>() > 0);
        CHECK_FALSE(view.at("face_vis").empty());
        CHECK_FALSE(view.at("edge_vis").empty());
    }
    REQUIRE(chudware::test::setEnvironment("CHUDWARE_SIM_THREADS", "4") == 0);
    const auto parallel = doc_view_metrics(request);
    REQUIRE_MESSAGE(parallel.value("ok", false), parallel.dump());
    CHECK(parallel.at("faces") == serial.at("faces"));
    CHECK(parallel.at("edges") == serial.at("edges"));
    CHECK(parallel.at("views") == serial.at("views"));
    // With a disposable TasksMax=20 service this demand runs out of launch slots
    // after some workers start. On an unconstrained host it may legitimately finish.
    // Either outcome must leave the native document usable, never abort or return
    // partially populated measurements as a successful response.
    REQUIRE(chudware::test::setEnvironment("CHUDWARE_SIM_THREADS", "64") == 0);
    json demand = request;
    demand["width"] = 1024;
    demand["height"] = 1024;
    const auto constrained = doc_view_metrics(demand);
    INFO(constrained.dump());
    if (constrained.value("ok", false)) {
        REQUIRE(constrained.at("views").size() == cameras.size());
        for (const auto& view : constrained.at("views")) {
            CHECK(view.at("fg_px").get<int>() > 0);
            CHECK_FALSE(view.at("face_vis").empty());
            CHECK_FALSE(view.at("edge_vis").empty());
        }
    } else {
        CHECK(constrained.at("code") == "metrics_failed");
        CHECK_FALSE(constrained.at("reason").get<std::string>().empty());
        CHECK_FALSE(constrained.contains("views"));
    }
    std::printf("[view_metrics] constrained launch outcome=%s\n",
                constrained.value("ok", false) ? "complete" : "metrics_failed");
    REQUIRE(chudware::test::setEnvironment("CHUDWARE_SIM_THREADS", "1") == 0);
    const auto recovered = doc_view_metrics(request);
    REQUIRE_MESSAGE(recovered.value("ok", false), recovered.dump());
    CHECK(recovered.at("faces") == serial.at("faces"));
    CHECK(recovered.at("edges") == serial.at("edges"));
    CHECK(recovered.at("views") == serial.at("views"));
}

TEST_CASE("selected face finish: body defaults, physics, caches and native nesting survive set and clear") {
    using namespace chudware::doc;
    const auto id = make_box_doc();
    AppearanceFiles files(id);
    doc_apply_ops(id, -1, json::array({
        {{"op", "set_material"}, {"key", "alu_6061"}},
        {{"op", "set_material"}, {"id", "b1"}, {"key", "steel_a36"}},
        {{"op", "set_appearance"}, {"id", "b1"}, {"color", {0.1, 0.2, 0.8}},
         {"metallic", 0.2}, {"roughness", 0.7}},
    }), false);
    const auto before = doc_tree(id).at("tree");
    auto cache = make_compile_cache();
    const auto initial = compile_document(before, json::object(), cache.get());
    REQUIRE(initial.ok);
    const auto inventory = face_sid_inventory(initial.shapes.at(0));
    REQUIRE(inventory.size() == 6);
    const auto selected = inventory.begin()->first;
    const auto face_id = inventory.begin()->second.at(0).first;
    const auto response = set_appearance(id, {
        {"faces", {selected}}, {"color", {0.9, 0.05, 0.1}}, {"metallic", 0.95}, {"roughness", 0.12}});
    const auto tree = response.at("tree");
    CHECK(tree.at("material") == before.at("material"));
    CHECK(tree.at("body_materials") == before.at("body_materials"));
    CHECK(response.at("volume").get<double>() == Approx(initial.volume));
    const auto direct = doc_tessellate_bodies(id);
    REQUIRE(direct.size() == 1);
    for (const auto& face : direct[0].faces.vec()) {
        const auto ap = face_appearance(direct[0], face.face_id);
        CHECK(ap.color[0] == Approx(face.face_id == face_id ? 0.9 : 0.1));
        CHECK(ap.metallic == Approx(face.face_id == face_id ? 0.95 : 0.2));
        CHECK(ap.roughness == Approx(face.face_id == face_id ? 0.12 : 0.7));
    }
    // Same retained compile cache + unchanged TShapes: metadata must change both
    // full-result and per-body cache keys, and the serialized APRG must reach its loader.
    auto check_compiled = [&](const json& document, bool painted) {
        const auto compiled = compile_document(document, json::object(), cache.get());
        REQUIRE(compiled.ok);
        render::DocMesh mesh;
        std::string error;
        REQUIRE(render::parseAicm(compiled.aicm.data(), compiled.aicm.size(), mesh, error));
        REQUIRE(mesh.bodies.size() == 1);
        for (const auto& face : mesh.bodies[0].faces) {
            float red = mesh.bodies[0].color[0], metal = mesh.bodies[0].metallic;
            float rough = mesh.bodies[0].roughness;
            for (const auto& ap : mesh.bodies[0].appearance_regions)
                if (face.face_id >= ap.first_face && face.face_id - ap.first_face < ap.face_count) {
                    red = ap.color[0]; metal = ap.metallic; rough = ap.roughness;
                }
            const bool chosen = painted && face.face_id == face_id;
            CHECK(red == Approx(chosen ? 0.9 : 0.1));
            CHECK(metal == Approx(chosen ? 0.95 : 0.2));
            CHECK(rough == Approx(chosen ? 0.12 : 0.7));
        }
    };
    check_compiled(tree, true);
    check_compiled(tree, true); // whole-result hit
    // The same finish saved by a build whose sid hash differs (older Windows builds used
    // MSVC's std::hash): the rest of the selector still finds the face.
    json foreign = tree;
    for (auto& [body, records] : foreign.at("face_appearances").items())
        for (auto& [name, record] : records.items()) record["selector"]["sid"] = "F0badid";
    check_compiled(foreign, true);
    auto path = files.dir / "face_finish.step+";
    doc_save(id, path.string());
    const std::string reopened = doc_open(path.string()).at("doc_id");
    CHECK(doc_tree(reopened).at("tree").at("face_appearances") == tree.at("face_appearances"));
    auto current = reopened;
    for (int depth = 0; depth < 3; ++depth) {
        const auto bodies = doc_tessellate_bodies(current);
        REQUIRE(bodies.size() == 1);
        for (const auto& face : bodies[0].faces.vec()) {
            const auto ap = face_appearance(bodies[0], face.face_id);
            CHECK(ap.color[0] == Approx(face.face_id == face_id ? 0.9 : 0.1));
            CHECK(ap.metallic == Approx(face.face_id == face_id ? 0.95 : 0.2));
            CHECK(ap.roughness == Approx(face.face_id == face_id ? 0.12 : 0.7));
        }
        if (depth == 2) break;
        current = doc_new("assembly", "FaceFinishAssembly").at("doc_id");
        doc_apply_ops(current, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"fixed", true}},
        }), false);
        path = files.dir / ("nested" + std::to_string(depth) + ".step+");
        doc_save(current, path.string());
    }
    const auto cleared = set_appearance(id, {{"faces", {selected}}, {"color", nullptr}}).at("tree");
    CHECK_FALSE(cleared.contains("face_appearances"));
    check_compiled(cleared, false);
    const auto restored = doc_tessellate_bodies(id);
    for (const auto& face : restored.at(0).faces.vec())
        check_face_appearance(restored[0], face.face_id, direct[0]);
}

TEST_CASE("selected face finish: queried bores and bosses match viewport picks in a multibody part") {
    using namespace chudware::doc;
    const auto id = make_box_doc();
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 10}, {"height", 20}, {"mode", "new"}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 5}, {"height", 20}, {"mode", "cut"}}}}}},
        {{"op", "set_appearance"}, {"id", "b2"}, {"color", {0.1, 0.2, 0.8}}},
    }), false);
    const auto queried = doc_query(id, {
        {"of", "face"}, {"body_id", 2}, {"surf", "cylinder"}}).at("matches");
    REQUIRE(queried.size() == 2);
    for (const auto& selected : queried) {
        const bool bore = selected.at("concavity") == "bore";
        set_appearance(id, {{"id", "b2"}, {"faces", {selected}},
            {"color", {bore ? 0.9 : 0.4, 0.05, 0.1}}, {"metallic", 0.95}, {"roughness", 0.12}});
    }
    const auto bodies = doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == 2);
    CHECK(bodies[0].appearance_regions.empty());
    for (const auto& face : bodies[1].faces.vec()) {
        const auto picked = doc_resolve_pick(id, 2, "face", face.face_id).at("selector");
        const auto appearance = face_appearance(bodies[1], face.face_id);
        if (picked.at("surf") == "cylinder") {
            const bool bore = picked.at("concavity") == "bore";
            CHECK(appearance.color[0] == Approx(bore ? 0.9 : 0.4));
            CHECK(appearance.metallic == Approx(0.95));
            CHECK(appearance.roughness == Approx(0.12));
            // Clearing through a viewport pick must remove the finish authored by query.
            set_appearance(id, {{"id", "b2"}, {"faces", {picked}}, {"color", nullptr}});
        } else {
            CHECK(appearance.color[0] == Approx(0.1));
        }
    }
    CHECK_FALSE(doc_tree(id).at("tree").contains("face_appearances"));
    CHECK(doc_tessellate_bodies(id).at(1).appearance_regions.empty());
}

TEST_CASE("selected face finish: every queried face of a moved turned part takes a finish by sid and by selector") {
    using namespace chudware::doc;
    const auto id = doc_new("part", "TurnedAppearance").at("doc_id").get<std::string>();
    AppearanceFiles files(id);
    auto line = [](const char* name, double r1, double z1, double r2, double z2) {
        return json{{"id", name}, {"type", "line"}, {"p1", {r1, z1}}, {"p2", {r2, z2}}};
    };
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
            {"refs", {{"plane", "plane.front"}}}, {"params", {
            {"entities", json::array({line("e1", 0, 0, 10, 0), line("e2", 10, 0, 10, 20),
                                      line("e3", 10, 20, 6, 32), line("e4", 6, 32, 6, 40),
                                      line("e5", 6, 40, 0, 40), line("e6", 0, 40, 0, 0)})},
            {"constraints", json::array()}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "revolve"}, {"name", "Barrel"},
            {"refs", {{"profile", {"$0"}}, {"axis", {{"kind", "datum"}, {"feature", "axis.z"}}}}},
            {"params", {{"mode", "new"}, {"angle", 360.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "transform"}, {"name", "Shift"}, {"params", {
            {"body", "$1"}, {"translate", {50.0, 7.0, -3.0}}}}}}},
    }), false);
    const auto queried = [](const std::string& doc) {
        return doc_query(doc, {{"of", "face"}, {"body_id", 1}}).at("matches");
    };
    const auto faces = queried(id);
    REQUIRE(faces.size() == 5);
    REQUIRE(std::count_if(faces.begin(), faces.end(),
                          [](const json& face) { return face.at("surf") == "cone"; }) == 1);
    auto painted = [](const std::string& doc) {
        const auto bodies = doc_tessellate_bodies(doc);
        REQUIRE(bodies.size() == 1);
        size_t count = 0;
        for (const auto& face : bodies[0].faces.vec())
            count += face_appearance(bodies[0], face.face_id).color[0] == Approx(0.9);
        return count;
    };
    for (const auto& face : faces)
        for (const json& name : {face.at("sid"), face}) {
            CAPTURE(name.dump());
            const auto tree = set_appearance(id, {{"faces", {name}}, {"color", {0.9, 0.05, 0.1}}}).at("tree");
            CHECK(tree.at("face_appearances").at("b1").size() == 1);
            CHECK(painted(id) == 1);
            // A second name for the same face changes its finish instead of adding one.
            CHECK(set_appearance(id, {{"faces", {face}}, {"color", {0.9, 0.1, 0.1}}})
                      .at("tree").at("face_appearances").at("b1").size() == 1);
            CHECK_FALSE(set_appearance(id, {{"faces", {name}}, {"color", nullptr}})
                            .at("tree").contains("face_appearances"));
            CHECK(painted(id) == 0);
        }
    json all = json::array();
    for (const auto& face : faces) all.push_back(face.at("sid"));
    set_appearance(id, {{"faces", all}, {"color", {0.9, 0.05, 0.1}}});
    const auto path = files.dir / "turned.step+";
    doc_save(id, path.string());
    doc_close(id);
    const std::string reopened = doc_open(path.string()).at("doc_id");
    CHECK(painted(reopened) == faces.size());
    for (const auto& face : queried(reopened)) {
        set_appearance(reopened, {{"faces", {face.at("sid")}}, {"color", {0.9, 0.1, 0.1}}});
        CHECK(painted(reopened) == faces.size());
    }
    const auto before = doc_tree(reopened);
    json moved = faces.front();
    moved["centroid"][0] = moved["centroid"][0].get<double>() + 1.0;
    CHECK_THROWS_AS(set_appearance(reopened, {{"faces", {moved}}, {"color", {1, 0, 0}}}), OpError);
    CHECK_THROWS_AS(set_appearance(reopened, {{"faces", {"Fffffff"}}, {"color", {1, 0, 0}}}), OpError);
    CHECK(doc_tree(reopened) == before);
}

TEST_CASE("selected face finish: unknown and colliding SIDs reject the entire transaction") {
    using namespace chudware::doc;
    const auto id = make_box_doc();
    const auto shape = compile_document(doc_tree(id).at("tree"), json::object()).shapes.at(0);
    const auto sid = face_sid_inventory(shape).begin()->first;
    const auto before = doc_tree(id);
    CHECK_THROWS_AS(set_appearance(id, {{"faces", {sid, "Fffffff"}}, {"color", {1, 0, 0}}}), OpError);
    CHECK(doc_tree(id) == before);
    CHECK_THROWS_AS(set_appearance(id, {{"faces", json::array()}, {"color", {1, 0, 0}}}), OpError);
    CHECK_THROWS_AS(set_appearance(id, {{"faces", {1}}, {"color", {1, 0, 0}}}), OpError);
    CHECK_THROWS_AS(set_appearance(id, {{"faces", {{{"kind", "edge"}, {"sid", sid}}}},
                                        {"color", {1, 0, 0}}}), OpError);
    const auto fid = before.at("tree").at("features").at(0).at("id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fid}, {"params", {{"height", 0.02}}}},
    }), false);
    const auto thin = doc_tree(id);
    const auto thin_shape = compile_document(thin.at("tree"), json::object()).shapes.at(0);
    const auto inventory = face_sid_inventory(thin_shape);
    std::string collision;
    for (const auto& [key, candidates] : inventory)
        if (candidates.size() > 1) { collision = key; break; }
    REQUIRE_FALSE(collision.empty()); // opposite faces round onto the same SID grid
    CHECK_THROWS_AS(doc_apply_ops(id, -1, json::array({
        {{"op", "set_material"}, {"key", "steel_a36"}},
        {{"op", "set_appearance"}, {"id", "b1"}, {"faces", {collision}}, {"color", {1, 0, 0}}},
    }), false), OpError);
    CHECK(doc_tree(id) == thin);
}

TEST_CASE("selected face finish: exact fingerprints distinguish faces sharing a SID") {
    using namespace chudware::doc;
    const auto id = make_box_doc();
    AppearanceFiles files(id);
    const auto fid = doc_tree(id).at("tree").at("features").at(0).at("id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fid}, {"params", {{"height", 0.02}}}},
    }), false);
    const auto shape = compile_document(doc_tree(id).at("tree"), json::object()).shapes.at(0);
    const auto inventory = face_sid_inventory(shape);
    std::vector<std::pair<uint32_t, json>> collision;
    for (const auto& [sid, candidates] : inventory)
        if (candidates.size() == 2) { collision = candidates; break; }
    REQUIRE(collision.size() == 2);
    const auto first = collision[0].second, second = collision[1].second;
    set_appearance(id, {{"faces", {first}}, {"color", {1, 0, 0}}});
    set_appearance(id, {{"faces", {second}}, {"color", {0, 1, 0}}});
    auto check_colors = [&](const std::string& current, bool first_painted, bool second_painted) {
        const auto bodies = doc_tessellate_bodies(current);
        REQUIRE(bodies.size() == 1);
        const auto live_shape = compile_document(doc_tree(current).at("tree"), json::object()).shapes.at(0);
        const auto live_inventory = face_sid_inventory(live_shape);
        for (const auto& [face_id, selector] : live_inventory.at(first.at("sid").get<std::string>())) {
            const auto appearance = face_appearance(bodies[0], face_id);
            const bool red = selector == first && first_painted;
            const bool green = selector == second && second_painted;
            CHECK(appearance.color[0] == Approx(red ? 1.0 : green ? 0.0 : bodies[0].color[0]));
            CHECK(appearance.color[1] == Approx(green ? 1.0 : red ? 0.0 : bodies[0].color[1]));
        }
    };
    check_colors(id, true, true);
    const auto path = files.dir / "colliding_face_finishes.step+";
    doc_save(id, path.string());
    const std::string reopened = doc_open(path.string()).at("doc_id");
    check_colors(reopened, true, true);
    set_appearance(reopened, {{"faces", {first}}, {"color", nullptr}});
    check_colors(reopened, false, true);
    set_appearance(reopened, {{"faces", {first}}, {"color", {1, 0, 0}}});
    auto stale = second;
    stale["centroid"][2] = 0.021;
    const auto before = doc_tree(reopened);
    CHECK_THROWS_AS(set_appearance(reopened, {{"faces", {stale}}, {"color", {0, 0, 1}}}), OpError);
    CHECK(doc_tree(reopened) == before);
    set_appearance(reopened, {{"faces", {first.at("sid")}}, {"color", nullptr}});
    check_colors(reopened, false, false);
}

TEST_CASE("selected face finish: stale fingerprints are inert even when a changed face keeps its SID") {
    using namespace chudware::doc;
    const auto id = make_box_doc();
    const auto selected = doc_query(id, {{"of", "face"}, {"side", "top"}}).at("matches").at(0);
    const auto sid = selected.at("sid");
    set_appearance(id, {{"faces", {selected}}, {"color", {1, 0, 0}}});
    const auto tree = doc_tree(id).at("tree");
    const auto fid = tree.at("features").at(0).at("id");
    doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fid}, {"params", {{"height", 12.02}}}},
    }), false);
    const auto now = doc_query(id, {{"of", "face"}, {"side", "top"}}).at("matches").at(0);
    CHECK(now.at("sid") == sid);
    const auto bodies = doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == 1);
    CHECK(bodies[0].appearance_regions.empty());
    CHECK(doc_tree(id).at("tree").at("face_appearances") == tree.at("face_appearances"));
    set_appearance(id, {{"faces", {sid}}, {"color", nullptr}});
    CHECK_FALSE(doc_tree(id).at("tree").contains("face_appearances"));
    // A new assignment must resolve against geometry AFTER all ops, not the old ordinal.
    const auto before = doc_tree(id);
    CHECK_THROWS_AS(doc_apply_ops(id, -1, json::array({
        {{"op", "set_appearance"}, {"id", "b1"}, {"faces", {sid}}, {"color", {1, 0, 0}}},
        {{"op", "edit_feature"}, {"id", fid}, {"params", {{"height", 20}}}},
    }), false), OpError);
    CHECK(doc_tree(id) == before);
}

TEST_CASE("set_appearance: full material (color+metallic+roughness) writes doc and bakes onto body") {
    std::string id = make_box_doc();
    json resp = set_appearance(id, json{{"color", json::array({0.80, 0.62, 0.28})},
                                        {"metallic", 0.95}, {"roughness", 0.30}});

    // (a) doc field is the contracted {color, metallic, roughness} object form.
    const json& ap = resp.at("tree").at("appearances");
    REQUIRE(ap.contains("b1"));
    const json& v = ap.at("b1");
    REQUIRE(v.is_object());
    CHECK(v.at("color")[0].get<double>() == Approx(0.80));
    CHECK(v.at("color")[2].get<double>() == Approx(0.28));
    CHECK(v.at("metallic").get<double>() == Approx(0.95));
    CHECK(v.at("roughness").get<double>() == Approx(0.30));

    // (b) the apply-ops tess metadata reports the new appearance (host body list / swatch).
    const json& body0 = resp.at("tess").at("bodies").at(0);
    CHECK(body0.at("color")[0].get<double>() == Approx(0.80));
    CHECK(body0.at("metallic").get<double>() == Approx(0.95));
    CHECK(body0.at("roughness").get<double>() == Approx(0.30));

    // (c) the render tessellation bakes it onto the actual AICM body (colour + material trailer).
    std::vector<aicm::AicmBody> bodies = chudware::doc::doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == 1);
    CHECK(bodies[0].color[0] == Approx(0.80f));
    CHECK(bodies[0].color[1] == Approx(0.62f));
    CHECK(bodies[0].color[2] == Approx(0.28f));
    CHECK(bodies[0].metallic == Approx(0.95f));
    CHECK(bodies[0].roughness == Approx(0.30f));
}

TEST_CASE("set_appearance: colour-only stores the bare [r,g,b] form and resets material to default") {
    std::string id = make_box_doc();
    // First set a metal, then a colour-only change -> material falls back to the dielectric default.
    set_appearance(id, json{{"color", json::array({0.80, 0.62, 0.28})}, {"metallic", 0.95}});
    json resp = set_appearance(id, json{{"color", json::array({0.10, 0.20, 0.30})}});

    const json& v = resp.at("tree").at("appearances").at("b1");
    REQUIRE(v.is_array());  // bare [r,g,b]
    CHECK(v[1].get<double>() == Approx(0.20));

    std::vector<aicm::AicmBody> bodies = chudware::doc::doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == 1);
    CHECK(bodies[0].color[0] == Approx(0.10f));
    CHECK(bodies[0].metallic == Approx(0.0f));   // colour-only -> default dielectric
    CHECK(bodies[0].roughness == Approx(0.5f));
}

TEST_CASE("set_appearance: null colour clears back to the default grey") {
    std::string id = make_box_doc();
    set_appearance(id, json{{"color", json::array({0.10, 0.20, 0.30})}});
    json resp = set_appearance(id, json{{"color", nullptr}});

    // Cleared: the b1 entry is gone (and with no entries the appearances object is dropped).
    const json& tree = resp.at("tree");
    bool cleared = !tree.contains("appearances") ||
                   !tree.at("appearances").is_object() ||
                   !tree.at("appearances").contains("b1");
    CHECK(cleared);

    std::vector<aicm::AicmBody> bodies = chudware::doc::doc_tessellate_bodies(id);
    REQUIRE(bodies.size() == 1);
    CHECK(bodies[0].color[0] == Approx(0.62f));  // back to the render default grey
}

TEST_CASE("set_appearance: appearance round-trips through the native .step+ save/open") {
    namespace fs = std::filesystem;
    std::string id = make_box_doc();
    set_appearance(id, json{{"color", json::array({0.80, 0.62, 0.28})},
                            {"metallic", 0.95}, {"roughness", 0.30}});

    AppearanceFiles files(id);
    const fs::path out = files.dir / "roundtrip.step+";
    json sv = chudware::doc::doc_save(id, out.string());
    REQUIRE(fs::exists(out));

    json op = chudware::doc::doc_open(out.string());
    std::string nid = op.at("doc_id").get<std::string>();

    // The reopened doc still carries the appearance, baked onto its tessellated body.
    std::vector<aicm::AicmBody> bodies = chudware::doc::doc_tessellate_bodies(nid);
    REQUIRE(bodies.size() == 1);
    CHECK(bodies[0].color[0] == Approx(0.80f));
    CHECK(bodies[0].color[2] == Approx(0.28f));
    CHECK(bodies[0].metallic == Approx(0.95f));
    CHECK(bodies[0].roughness == Approx(0.30f));

    std::error_code ec;
    fs::remove(out, ec);
}

TEST_CASE("set_appearance: out-of-range components are clamped, missing id is rejected") {
    std::string id = make_box_doc();
    json resp = set_appearance(id, json{{"color", json::array({1.5, -0.2, 0.5})}});
    const json& v = resp.at("tree").at("appearances").at("b1");
    CHECK(v[0].get<double>() == Approx(1.0));  // clamped high
    CHECK(v[1].get<double>() == Approx(0.0));  // clamped low
    CHECK(v[2].get<double>() == Approx(0.5));

    // A set_appearance without a body id is a contract error.
    bool threw = false;
    try {
        chudware::doc::doc_apply_ops(
            id, -1, json::array({json{{"op", "set_appearance"},
                                      {"color", json::array({0, 0, 0})}}}), false);
    } catch (const chudware::doc::OpError&) {
        threw = true;
    }
    CHECK(threw);
}

TEST_CASE("rendering rigid instances shares local triangles and keeps placements independent") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto source = files.dir / "rigid.step+";
    doc_save(part, source.string());
    const std::string assembly = doc_new("assembly", "Turned").at("doc_id");
    const json at = {0.6, -0.8, 0, 57, 0.8, 0.6, 0, -42, 0, 0, 1, 8, 0, 0, 0, 1};
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", source.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", source.string()}}},
         {"transform", at}, {"fixed", true}},
    }), false);
    const auto before = doc_tessellate_bodies(assembly);
    REQUIRE(before.size() == 2);
    const auto& base = before[0];
    const auto& turned = before[1];
    REQUIRE_FALSE(base.idx.empty());
    CHECK(base.idx.data() == turned.idx.data());
    REQUIRE(base.pos.size() == turned.pos.size());
    REQUIRE(base.nrm.size() == turned.nrm.size());
    for (std::size_t i = 0; i + 2 < base.pos.size(); i += 3) {
        CHECK(turned.pos[i] == doctest::Approx(0.6 * base.pos[i] - 0.8 * base.pos[i + 1] + 57));
        CHECK(turned.pos[i + 1] == doctest::Approx(0.8 * base.pos[i] + 0.6 * base.pos[i + 1] - 42));
        CHECK(turned.pos[i + 2] == doctest::Approx(base.pos[i + 2] + 8));
    }
    for (std::size_t i = 0; i + 2 < base.nrm.size(); i += 3) {
        CHECK(turned.nrm[i] == doctest::Approx(0.6 * base.nrm[i] - 0.8 * base.nrm[i + 1]));
        CHECK(turned.nrm[i + 1] == doctest::Approx(0.8 * base.nrm[i] + 0.6 * base.nrm[i + 1]));
        CHECK(turned.nrm[i + 2] == doctest::Approx(base.nrm[i + 2]));
    }
    const auto picture = files.dir / "single.png";
    const auto view = json{{"dir", {1, 1, 1}}, {"body_ids", {2}}};
    REQUIRE(doc_render_view(assembly, picture.string(), view).value("ok", false));
    const auto after = doc_tessellate_bodies(assembly);
    REQUIRE(after.size() == 2);
    CHECK(after[1].pos.vec() == turned.pos.vec());
    CHECK(after[0].pos.vec() == base.pos.vec());
    CHECK(after[0].idx.data() == base.idx.data());
    doc_close(assembly);
}

TEST_CASE("an assembly's placed meshes are kept until it changes") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto source = files.dir / "kept.step+";
    doc_save(part, source.string());
    const auto placed = [&](double x) {
        return json{1, 0, 0, x, 0, 1, 0, 5, 0, 0, 1, 0, 0, 0, 0, 1};
    };
    const std::string assembly = doc_new("assembly", "Kept").at("doc_id");
    json ops = json::array();
    for (double x : {30.0, 90.0})
        ops.push_back({{"op", "asm_insert_component"}, {"source", {{"path", source.string()}}},
                       {"transform", placed(x)}, {"fixed", true}});
    doc_apply_ops(assembly, -1, ops, false);
    auto first = doc_tessellate_bodies(assembly);
    REQUIRE(first.size() == 2);
    const auto points = first[1].pos.vec();
    CHECK(doc_tessellate_bodies(assembly)[1].pos.data() == first[1].pos.data());
    // A caller that changes its copy does not change the kept one.
    first[1].pos[0] += 100.0f;
    CHECK(doc_tessellate_bodies(assembly)[1].pos.vec() == points);
    // An exploded render has its own places, and neither is mistaken for the other.
    const auto picture = [&](const char* name) {
        const auto path = files.dir / name;
        REQUIRE(doc_render_view(assembly, path.string(), json{{"dir", {1, 1, 1}}}).value("ok", false));
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto together = picture("together.png");
    REQUIRE(doc_set_render_explode(assembly, true).value("ok", false));
    CHECK(picture("apart.png") != together);
    CHECK(doc_tessellate_bodies(assembly)[1].pos.vec() == points);
    REQUIRE(doc_set_render_explode(assembly, false).value("ok", false));
    CHECK(picture("again.png") == together);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", source.string()}}},
         {"transform", placed(150)}, {"fixed", true}}}), false);
    CHECK(doc_tessellate_bodies(assembly).size() == 3);
    doc_undo(assembly);
    const auto undone = doc_tessellate_bodies(assembly);
    REQUIRE(undone.size() == 2);
    CHECK(undone[1].pos.vec() == points);
    doc_close(assembly);
}

TEST_CASE("assembly appearance: unstyled repeated components match the standalone part") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto path = files.dir / "neutral.step+";
    doc_save(part, path.string());
    const auto standalone = doc_tessellate_bodies(part);
    REQUIRE(standalone.size() == 1);
    const std::string assembly = doc_new("assembly", "NeutralAssembly").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"fixed", true}},
    }), false);
    const auto bodies = doc_tessellate_bodies(assembly);
    REQUIRE(bodies.size() == 2);
    for (size_t i = 0; i < bodies.size(); ++i) {
        CHECK(bodies[i].body_id == i + 1);
        REQUIRE(bodies[i].faces.size() == standalone[0].faces.size());
        for (size_t fi = 0; fi < bodies[i].faces.size(); ++fi) {
            CHECK(bodies[i].faces[fi].face_id == standalone[0].faces[fi].face_id);
            check_face_appearance(bodies[i], bodies[i].faces[fi].face_id, standalone[0]);
        }
    }
}

TEST_CASE("assembly appearance: multibody colors and finishes inherit through nesting and overrides") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "Second"}, {"params", {
                {"length", 10}, {"width", 10}, {"height", 10},
                {"at", {60, 0, 0}}, {"mode", "new"}}}}}},
        {{"op", "set_appearance"}, {"id", "b1"}, {"color", {0.85, 0.05, 0.05}},
         {"metallic", 0.9}, {"roughness", 0.2}},
        {{"op", "set_appearance"}, {"id", "b2"}, {"color", {0.05, 0.05, 0.85}},
         {"metallic", 0.1}, {"roughness", 0.8}},
    }), false);
    const auto standalone = doc_tessellate_bodies(part);
    REQUIRE(standalone.size() == 2);
    const auto part_path = files.dir / "two_bodies.step+";
    doc_save(part, part_path.string());
    SUBCASE("source compiled from features instead of solved BREP cache") {
        auto saved = stepplus_open(part_path.string());
        saved.extra.erase("cache.json");
        saved.extra.erase("cache.brep");
        saved.extra.erase("cache.aicm");
        stepplus_save(saved.doc, part_path.string(), saved.extra);
    }
    SUBCASE("source loaded from solved BREP cache") {}
    const std::string child = doc_new("assembly", "ColoredChild").at("doc_id");
    doc_apply_ops(child, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}},
        // A color-only component override retains the source finishes, not its colors.
        {{"op", "set_appearance"}, {"id", "b2"}, {"color", {0.05, 0.75, 0.05}}},
    }), false);
    const auto child_bodies = doc_tessellate_bodies(child);
    REQUIRE(child_bodies.size() == 2);
    const uint32_t faces_per_part =
        static_cast<uint32_t>(standalone[0].faces.size() + standalone[1].faces.size());
    REQUIRE(child_bodies[0].faces.size() == faces_per_part);
    const auto child_path = files.dir / "child.step+";
    doc_save(child, child_path.string());
    const std::string parent = doc_new("assembly", "ColoredParent").at("doc_id");
    doc_apply_ops(parent, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", child_path.string()}}}, {"fixed", true}},
    }), false);
    const auto nested = doc_tessellate_bodies(parent);
    REQUIRE(nested.size() == 1);  // a component remains one selector/world body
    CHECK(nested[0].body_id == 1);
    REQUIRE(nested[0].faces.size() == 2 * faces_per_part);
    for (uint32_t fi = 1; fi <= 2 * faces_per_part; ++fi) {
        const size_t source = ((fi - 1) % faces_per_part) >= standalone[0].faces.size() ? 1 : 0;
        aicm::AicmBody expected = standalone[source];
        if (fi > faces_per_part) {
            expected.color[0] = 0.05f; expected.color[1] = 0.75f; expected.color[2] = 0.05f;
        }
        CHECK(nested[0].faces[fi - 1].face_id == fi);
        check_face_appearance(nested[0], fi, expected);
    }
    // An outer override wins over both authored source and inner component overrides.
    set_appearance(parent, {{"color", {0.3, 0.3, 0.3}}, {"metallic", 0.4}, {"roughness", 0.6}});
    const auto overridden = doc_tessellate_bodies(parent);
    REQUIRE(overridden.size() == 1);
    CHECK(overridden[0].body_id == nested[0].body_id);
    CHECK(overridden[0].pos.vec() == nested[0].pos.vec());
    CHECK(overridden[0].idx.vec() == nested[0].idx.vec());
    REQUIRE(overridden[0].faces.size() == nested[0].faces.size());
    aicm::AicmBody expected;
    expected.color[0] = expected.color[1] = expected.color[2] = 0.3f;
    expected.metallic = 0.4f; expected.roughness = 0.6f;
    for (size_t fi = 0; fi < overridden[0].faces.size(); ++fi) {
        CHECK(overridden[0].faces[fi].face_id == nested[0].faces[fi].face_id);
        check_face_appearance(overridden[0], overridden[0].faces[fi].face_id, expected);
    }
}

TEST_CASE("assembly appearance: a descendant edit invalidates the outer saved display cache") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto part_path = files.dir / "leaf.step+";
    set_appearance(part, {{"color", {0.9, 0.05, 0.05}}});
    doc_save(part, part_path.string());
    const auto old_time = std::filesystem::last_write_time(part_path);
    const std::string child = doc_new("assembly", "CachedChildAppearance").at("doc_id");
    doc_apply_ops(child, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}},
    }), false);
    const auto child_path = files.dir / "child.step+";
    doc_save(child, child_path.string());
    const std::string parent = doc_new("assembly", "CachedParentAppearance").at("doc_id");
    doc_apply_ops(parent, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", child_path.string()}}}, {"fixed", true}},
    }), false);
    const auto parent_path = files.dir / "parent.step+";
    doc_save(parent, parent_path.string());
    REQUIRE(doc_close(parent));
    const json before = doc_open(parent_path.string());
    REQUIRE(before.value("cache_hit", false));
    CHECK(before.at("tess").at("bodies").at(0).at("color")[0].get<float>() == Approx(0.9f));
    REQUIRE(doc_close(before.at("doc_id").get<std::string>()));

    // The child assembly and outer document stay byte-for-byte unchanged. Only the
    // leaf source changes; force a distinct timestamp without sleeping on coarse filesystems.
    set_appearance(part, {{"color", {0.05, 0.05, 0.9}}});
    doc_save(part, part_path.string());
    std::filesystem::last_write_time(part_path, old_time + std::chrono::seconds(2));
    const json after = doc_open(parent_path.string());
    // Inspect the immediate display response, not doc_tessellate_bodies: that lazy
    // recompilation would conceal an incorrect cold-cache hit from the host.
    const json& color = after.at("tess").at("bodies").at(0).at("color");
    CHECK(color[0].get<float>() == Approx(0.05f));
    CHECK(color[2].get<float>() == Approx(0.9f));
    REQUIRE(doc_close(after.at("doc_id").get<std::string>()));
}

TEST_CASE("selected face finish: an older display-cache epoch cannot hide a saved override") {
    using namespace chudware::doc;
    const auto id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "old_face_cache.step+";
    set_appearance(id, {{"color", {0.1, 0.2, 0.8}}});
    doc_save(id, path.string());
    const auto unpainted_mesh = stepplus_open(path.string()).extra.at("cache.aicm");
    const auto compiled = compile_document(doc_tree(id).at("tree"), json::object());
    REQUIRE(compiled.ok);
    const auto inventory = face_sid_inventory(compiled.shapes.at(0));
    REQUIRE(inventory.size() == 6);
    const auto selected = inventory.begin()->first;
    const auto face_id = inventory.begin()->second.at(0).first;
    set_appearance(id, {{"faces", {selected}}, {"color", {0.9, 0.05, 0.1}}});
    doc_save(id, path.string());
    auto stored = stepplus_open(path.string());
    auto header = json::parse(stored.extra.at("cache.json"));
    // A prior writer preserves unknown document fields but does not render them.
    // Its otherwise matching cache must not supersede the authored face finish.
    header["engine"] = "chudware-geomcache/2;occt=" OCC_VERSION_COMPLETE;
    stored.extra["cache.json"] = header.dump();
    stored.extra["cache.aicm"] = unpainted_mesh;
    stepplus_save(stored.doc, path.string(), stored.extra);
    REQUIRE(doc_close(id));
    const auto reopened = doc_open(path.string());
    CHECK_FALSE(reopened.value("cache_hit", false));
    // Inspect the immediate host display, before any lazy geometry recompilation.
    render::DocMesh mesh;
    std::string error;
    REQUIRE(render::loadAicmFile(reopened.at("tess").at("aicm_path"), mesh, error));
    REQUIRE(mesh.bodies.size() == 1);
    float red = mesh.bodies[0].color[0];
    for (const auto& region : mesh.bodies[0].appearance_regions)
        if (face_id >= region.first_face && face_id - region.first_face < region.face_count)
            red = region.color[0];
    CHECK(red == Approx(0.9));
    REQUIRE(doc_close(reopened.at("doc_id").get<std::string>()));
}

// ---------------------------------------------------------------- persisted build state
// cache.ckpt + warm open (contracts/stepplus.md §4): a reopened part never re-runs its
// feature tree while its caches are valid, its first edit executes only the edited tail,
// and every cache skip is visible in the RPC result.
namespace {

// Box + two independent boxes: three features, three bodies.
std::string make_three_box_part() {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "Second"}, {"params", {
                {"length", 10}, {"width", 10}, {"height", 10},
                {"at", {60, 0, 0}}, {"mode", "new"}}}}}},
        {{"op", "add_feature"}, {"feature", {
            {"type", "box"}, {"name", "Third"}, {"params", {
                {"length", 8}, {"width", 8}, {"height", 8},
                {"at", {-60, 0, 0}}, {"mode", "new"}}}}}},
    }), false);
    return id;
}

constexpr double kThreeBoxVolume = 40.0 * 24.0 * 12.0 + 1000.0 + 512.0;

long long executed_since(const json& before) {
    return chudware::doc::compile_cache_stats().at("features_executed").get<long long>() -
           before.at("features_executed").get<long long>();
}

bool has_entry(const json& cache, const std::string& name) {
    for (const json& e : cache.at("entries"))
        if (e == name) return true;
    return false;
}

// Every member of a ZIP container, decompressed, by name.
std::map<std::string, std::string> zip_members(const std::filesystem::path& path) {
    mz_zip_archive zip;
    std::memset(&zip, 0, sizeof(zip));
    REQUIRE(mz_zip_reader_init_file(&zip, path.string().c_str(), 0));
    std::map<std::string, std::string> members;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        mz_zip_archive_file_stat st;
        REQUIRE(mz_zip_reader_file_stat(&zip, i, &st));
        std::size_t size = 0;
        void* data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        REQUIRE((data || size == 0));
        members[st.m_filename] = std::string(static_cast<const char*>(data), size);
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    return members;
}

std::string file_bytes(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    REQUIRE(stream.good());
    return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

// Rewrite a saved container with `edit` applied to its document/extra entries.
template <typename Edit>
void rewrite_container(const std::filesystem::path& path, Edit edit) {
    auto stored = chudware::doc::stepplus_open(path.string());
    edit(stored);
    chudware::doc::stepplus_save(stored.doc, path.string(), stored.extra);
}

// The tool is a real independent solid. A missing downstream boolean operand
// leaves it alive in compile_document's diagnostic partial result.
json boolean_tool_tree(bool broken) {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    json tree = doc_tree(id).at("tree");
    const std::string base = tree.at("features").at(0).at("id");
    REQUIRE(doc_close(id));
    tree["features"].push_back({
        {"id", "f90"}, {"type", "box"}, {"name", "StandaloneTool"}, {"suppressed", false},
        {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 20.0},
                    {"at", {0, 0, 0}}, {"merge", false}}},
        {"refs", json::object()}});
    tree["features"].push_back({
        {"id", "f91"}, {"type", "boolean"}, {"name", "ConsumeTool"}, {"suppressed", false},
        {"params", {{"op", "subtract"}}},
        {"refs", {{"targets", json::array({base})},
                  {"tools", json::array({broken ? "f999" : "f90"})}}}});
    return tree;
}

void write_zip_members(const std::filesystem::path& path,
                       const std::map<std::string, std::string>& members,
                       mz_uint level = MZ_NO_COMPRESSION) {
    mz_zip_archive zip{};
    REQUIRE(mz_zip_writer_init_file(&zip, path.string().c_str(), 0));
    for (const auto& [name, bytes] : members)
        REQUIRE(mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), level));
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    mz_zip_writer_end(&zip);
}

bool session_dirty(const std::string& id) {
    const json docs = chudware::doc::doc_list();
    for (const auto& entry : docs.at("docs"))
        if (entry.at("doc_id") == id) return entry.at("dirty").get<bool>();
    throw std::runtime_error("session missing");
}

const json& feature_with_id(const json& tree, const std::string& id) {
    for (const auto& feature : tree.at("features"))
        if (feature.value("id", std::string()) == id) return feature;
    throw std::runtime_error("feature missing");
}

const json& fillet_status(const json& response, const std::string& id) {
    for (const auto& status : response.at("rebuild").at("feature_status"))
        if (status.value("id", std::string()) == id) return status.at("data").at("fillet");
    throw std::runtime_error("fillet status missing");
}

json add_vertical_fillet(const std::string& id, const json& radius) {
    return chudware::doc::doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Corners"},
            {"params", {{"type", "constant"}, {"radius", radius}}},
            {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}},
    }), false);
}

double rounded_box_volume(double width, double radius) {
    return 40.0 * width * 12.0 - (4.0 - std::acos(-1.0)) * radius * radius * 12.0;
}

// The ops response's volume uses display triangulation; mass evaluation
// integrates the surviving B-rep for comparisons with analytic geometry.
double exact_doc_volume(const std::string& id) {
    return chudware::doc::doc_eval_mass(id, 0).at("volume_mm3").get<double>();
}

}  // namespace

TEST_CASE("repeat save uses only matching build members of the current part") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "repeat.step+";
    doc_save(id, path.string());
    const auto initial = zip_members(path);
    const auto recovery = files.dir / "recovery.step+";
    doc_save(id, recovery.string(), true);
    const auto recovered = zip_members(recovery);
    for (const auto name : {"geometry.step", "cache.brep", "cache.ckpt"}) {
        const auto& bytes = initial.at(name);
        REQUIRE_FALSE(bytes.empty());
        CHECK(recovered.at(name) == bytes);
        SavedBuildMember key;
        key.remember(bytes);
        CHECK(key.read_matching(path.string(), name) == bytes);
        CHECK(key.read_matching((files.dir / "absent.step+").string(), name).empty());
        CHECK(key.read_matching(path.string(), "missing").empty());
        ++key.bytes;
        CHECK(key.read_matching(path.string(), name).empty());
        std::string different = bytes;
        different.back() ^= 1;
        key.remember(different);
        CHECK(key.read_matching(path.string(), name).empty());
    }

    doc_save(id, path.string());
    const auto repeated = zip_members(path);
    for (const auto name : {"geometry.step", "cache.brep", "cache.ckpt"})
        CHECK(repeated.at(name) == initial.at(name));
    const auto fid = doc_tree(id).at("tree").at("features").at(0).at("id");
    const auto edited = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", fid}, {"params", {{"height", 19.0}}}}}), false);
    REQUIRE(edited.at("volume").get<double>() == Approx(40.0 * 24.0 * 19.0));
    doc_save(id, path.string());
    const auto updated = zip_members(path);
    for (const auto name : {"geometry.step", "cache.brep", "cache.ckpt"}) {
        REQUIRE_FALSE(updated.at(name).empty());
        CHECK(updated.at(name) != initial.at(name));
    }
    doc_save(id, path.string());
    CHECK(zip_members(path).at("geometry.step") == updated.at("geometry.step"));
    CHECK(doc_close(id));
    const auto reopened = doc_open(path.string());
    CHECK(reopened.at("warm") == true);
    CHECK(reopened.at("volume").get<double>() == Approx(40.0 * 24.0 * 19.0));
    const auto reopened_id = reopened.at("doc_id").get<std::string>();
    const auto resaved = doc_save(reopened_id, path.string());
    CHECK(resaved.at("cache").at("checkpoints").value("reused_from_open", false));
    CHECK(zip_members(path).at("cache.ckpt") == updated.at("cache.ckpt"));
    CHECK(doc_close(reopened_id));
}

// A 504-feature palm saved 105 MB of checkpoints into a 121 MB file, over GitHub's file limit.
// doc_save(cache="result") leaves them out, and the choice holds for the next save.
TEST_CASE("doc_save cache policy leaves the rebuild caches out and the part reopens") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "lean.step+";
    doc_save(id, path.string(), false, false, false, nullptr, {}, "result");
    auto members = zip_members(path);
    CHECK(members.count("cache.ckpt") == 0);
    CHECK(members.count("geometry.step") == 1);
    CHECK(members.count("cache.aicm") == 1);
    doc_save(id, path.string());  // no cache given: the part keeps its choice
    CHECK(zip_members(path).count("cache.ckpt") == 0);
    doc_save(id, path.string(), false, false, false, nullptr, {}, "none");
    members = zip_members(path);
    CHECK(members.count("cache.ckpt") == 0);
    CHECK(members.count("cache.aicm") == 0);
    CHECK_THROWS(doc_save(id, path.string(), false, false, false, nullptr, {}, "some"));
    doc_close(id);
    const std::string reopened = doc_open(path.string()).at("doc_id");
    CHECK(doc_tree(reopened).at("tree").at("features").size() == 3);
    CHECK(doc_apply_ops(reopened, -1, json::array(), false).value("volume", 0.0) ==
          Approx(kThreeBoxVolume));
    doc_save(reopened, path.string(), false, false, false, nullptr, {}, "full");
    CHECK(zip_members(path).count("cache.ckpt") == 1);
}

namespace {
// FNV-1a over the whole text of a document without its id: what stepplus_doc_hash has to give.
std::string dumped_hash(json doc) {
    if (doc.is_object()) doc.erase("id");
    std::uint64_t h = 1469598103934665603ULL;
    for (const unsigned char c : doc.dump(2)) h = (h ^ c) * 1099511628211ULL;
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(h));
    return text;
}
}  // namespace

// The same for documents that the engine makes. Were the text another one, every saved cache would miss.
TEST_CASE("the text and the hash of a part and an assembly are those of dump(2), also after reopening") {
    using namespace chudware::doc;
    AppearanceFiles files("document-text");
    const auto check = [](const json& doc) {
        CHECK(editable_document_json(doc) == doc.dump(2));
        CHECK(stepplus_doc_hash(doc) == dumped_hash(doc));
    };
    const auto check_saved = [&](const std::string& id, const std::filesystem::path& path) {
        check(doc_tree(id).at("tree"));
        doc_save(id, path.string());
        doc_close(id);
        const json saved = stepplus_open(path.string()).doc;
        check(saved);
        CHECK(zip_members(path).at("document.json") == saved.dump(2));
        const json opened = doc_open(path.string());
        CHECK(opened.at("cache_hit") == true);
        const std::string again = opened.at("doc_id");
        check(doc_tree(again).at("tree"));
        doc_close(again);
    };

    const std::string part = doc_new("part", "Tr\u00e4ger \u65e5\u672c").at("doc_id");
    const auto line = [](const char* id, double x1, double y1, double x2, double y2) {
        return json{{"id", id}, {"type", "line"}, {"construction", false},
                    {"p1", {x1, y1}}, {"p2", {x2, y2}}};
    };
    const json sketched = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Umri\u00df"}, {"params",
            {{"entities", {line("e1", 0, 0, 40, 0), line("e2", 40, 0, 40, 20.1), line("e3", 40, 20.1, 0, 20.1),
                           line("e4", 0, 20.1, 0, 0)}}, {"constraints", json::array()}}},
            {"refs", {{"plane", "plane.top"}}}}}}}), false);
    const json profile = {{"kind", "region"}, {"sketch", sketched.at("id_map").at("$0")}};
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
            {"params", {{"depth", 8.0}, {"mode", "boss"}, {"end", "blind"}}},
            {"refs", {{"profile", json::array({profile})}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "Bohrung \u00f8 4"},
            {"params", {{"style", "simple"}, {"diameter", 4.0}, {"end", "through_all"},
                        {"positions", json::array({json::array({10.0, 10.0})})}}},
            {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}},
        {{"op", "set_material"}, {"key", "alu_6061"}},
        {{"op", "set_appearance"}, {"id", "b1"}, {"color", {0.1, 0.2, 0.8}}}}), false);
    for (const json& status : built.at("rebuild").at("feature_status"))
        REQUIRE_MESSAGE(status.at("ok") == true, status.dump());
    const auto part_path = files.dir / "part.step+";
    check_saved(part, part_path);

    const std::string assembly = doc_new("assembly", "Gestell \"\u00e9\"").at("doc_id");
    const auto placed = [&](double x, bool fixed) {
        return json{{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", fixed},
                    {"transform", {1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}};
    };
    const json ids = doc_apply_ops(assembly, -1, json::array({placed(0, true), placed(60.3, false),
                                                              placed(-60, true)}), false).at("id_map");
    const auto face = [&](const char* component) {
        return json{{"component", ids.at(component)}, {"selector",
                    {{"kind", "face"}, {"centroid", {40.0, 10.05, 4.0}}}}};
    };
    doc_apply_ops(assembly, -1, json::array({{{"op", "asm_add_mate"}, {"mate", {{"type", "distance"},
        {"value", {{"value", 12.5}, {"expr", nullptr}}}, {"align", "aligned"}, {"suppressed", false},
        {"refs", json::array({face("$0"), face("$1")})}}}}}), false);
    CHECK(doc_tree(assembly).at("tree").at("components").size() == 3);
    CHECK(doc_tree(assembly).at("tree").at("mates").size() == 1);
    check_saved(assembly, files.dir / "assembly.step+");
}

TEST_CASE("a document is hashed and measured as the text it is saved as, without its id") {
    using namespace chudware::doc;
    for (const char* text : {R"({})", R"({"id": "a"})", R"({"id": "a", "z": {}})", R"({"a": []})",
                             R"({"a": {"id": [1, {"b": null}, []]}, "id": "x", "q\"\n": "\u00e9\u65e5"})",
                             R"({"a": 0.1, "b": [1e300, -0.0, 12345678901234567890], "i": {}, "id": {"id": 1}})",
                             R"([1, {"id": 2}])", R"("id")", R"(null)",
                             R"({"features": [], "id": 1})", R"({"features": [{}, 1, {"id": "f1", "params": {}}]})",
                             R"({"features": [{"id": "f1", "params": {"embedded_brep": "QUJD+/==", "r": {"a": [1]}}},
                                 {"embedded_brep": "QQ==", "params": {"embedded_brep": "a\"\n\u00e9"}}], "id": "d"})"}) {
        const json doc = json::parse(text);
        CAPTURE(text);
        CHECK(stepplus_doc_hash(doc) == dumped_hash(doc));
        CHECK(editable_document_json(doc) == doc.dump(2));
    }

    // A document above the limit of an entry is refused as the archive writer refuses it, but
    // before a save builds its STEP model.
    json doc{{"schema", "aicad.part/1"}, {"features", json::array()}, {"note", ""}};
    doc["note"] = std::string(kMaxEditableEntryBytes - editable_document_json(doc).size(), 'n');
    CHECK_NOTHROW(require_savable_size(doc));
    doc["note"].get_ref<std::string&>() += 'n';
    CHECK_THROWS_WITH_AS(require_savable_size(doc), doctest::Contains("exceed archive limits"), OpError);
    AppearanceFiles files("too-large");
    const auto path = files.dir / "large.step+";
    CHECK_THROWS_WITH_AS(stepplus_save(doc, path.string(), {}), doctest::Contains("exceed archive limits"),
                         OpError);
    CHECK_FALSE(std::filesystem::exists(path));
}

TEST_CASE("fillet correction is one undoable literal edit with matching saved geometry") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "literal-fillet.step+";
    const json result = add_vertical_fillet(id, {{"value", 100.0}, {"expr", nullptr}});
    INFO(result.dump());
    REQUIRE_FALSE(result.contains("rejected_tree"));
    const std::string fid = result.at("id_map").at("$0");
    const auto& status = fillet_status(result, fid);
    const double effective = status.at("effective").at("radius").get<double>();
    CHECK(status.at("requested").at("radius") == 100.0);
    CHECK(status.at("adjustment") == "upper");
    CHECK(status.at("selected_edges") == 4);
    CHECK(status.at("covered_edges") == 4);
    CHECK(status.at("probes").get<int>() > 1);
    CHECK(status.at("tolerance_mm").get<double>() > 0.0);
    REQUIRE(effective > 0.0);
    REQUIRE(effective <= 12.0 + 1e-5);
    CHECK(feature_with_id(result.at("tree"), fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    const json immediately_saved = doc_save(id, path.string());
    CHECK(immediately_saved.at("cache").at("checkpoints").at("full_result") == true);
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    const auto before_immediate_open = compile_cache_stats();
    const json immediate_open = doc_open(path.string());
    CHECK(immediate_open.at("cache_hit") == true);
    CHECK(immediate_open.at("warm") == true);
    CHECK(executed_since(before_immediate_open) == 0);
    CHECK(feature_with_id(immediate_open.at("tree"), fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    CHECK(immediate_open.at("volume").get<double>() == Approx(result.at("volume").get<double>()));
    CHECK(exact_doc_volume(immediate_open.at("doc_id").get<std::string>()) ==
          Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    REQUIRE(doc_close(immediate_open.at("doc_id")));

    const json before_rejection = doc_tree(id);
    const json refused = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"},
            {"params", {{"radius", 2.0}}},
            {"refs", {{"edges", json::array({
                json{{"kind", "edge"}, {"centroid", {1000.0, 1000.0, 1000.0}}}
            })}}}}}},
    }), false);
    REQUIRE(refused.contains("rejected_tree"));
    CHECK(refused.at("revision") == result.at("revision"));
    CHECK(refused.at("id_map").empty());
    const auto& refused_status = refused.at("rebuild").at("feature_status").back();
    CHECK_FALSE(refused_status.at("ok").get<bool>());
    CHECK_FALSE(refused_status.at("error").get<std::string>().empty());
    CHECK(refused.at("tess") == result.at("tess"));
    CHECK(refused.at("volume").get<double>() == Approx(result.at("volume").get<double>()));
    CHECK(doc_tree(id) == before_rejection);
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    const json undone = doc_undo(id);
    CHECK(undone.at("tree").at("features").size() == 1);
    CHECK(undone.at("volume").get<double>() == Approx(40.0 * 24.0 * 12.0));
    CHECK(exact_doc_volume(id) == Approx(40.0 * 24.0 * 12.0));
    const json redone = doc_redo(id);
    CHECK(feature_with_id(redone.at("tree"), fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    CHECK(redone.at("volume").get<double>() == Approx(result.at("volume").get<double>()));
    const json saved = doc_save(id, path.string());
    CHECK(saved.at("cache").at("checkpoints").at("full_result") == true);
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    REQUIRE(doc_close(id));
    const auto before = compile_cache_stats();
    const json reopened = doc_open(path.string());
    INFO(reopened.dump());
    CHECK(reopened.at("cache_hit") == true);
    CHECK(reopened.at("warm") == true);
    CHECK(executed_since(before) == 0);
    CHECK(feature_with_id(reopened.at("tree"), fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    CHECK(reopened.at("volume").get<double>() == Approx(result.at("volume").get<double>()));
    CHECK(exact_doc_volume(reopened.at("doc_id").get<std::string>()) ==
          Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    REQUIRE(doc_close(reopened.at("doc_id")));
}

// A fillet search that the wall-clock safety stop interrupts must fail the feature. Before,
// a busy machine returned a smaller radius that was written into the authored dimension and
// the saved build, as if the request did not fit.
TEST_CASE("a fillet correction stopped by its safety limit fails instead of rewriting the radius") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    const json before = doc_tree(id);
    geom::set_fillet_safety_limit(std::chrono::milliseconds(1));
    const json stopped = add_vertical_fillet(id, {{"value", 100.0}, {"expr", nullptr}});
    geom::set_fillet_safety_limit(std::chrono::milliseconds(0));
    INFO(stopped.dump());
    REQUIRE(stopped.contains("rejected_tree"));
    const auto& status = stopped.at("rebuild").at("feature_status").back();
    CHECK_FALSE(status.at("ok").get<bool>());
    CHECK(status.at("error").get<std::string>().find("fillet search stopped") != std::string::npos);
    CHECK(doc_tree(id) == before);
    CHECK(exact_doc_volume(id) == Approx(40.0 * 24.0 * 12.0));

    // The same request on the default limit is the ordinary correction.
    const json corrected = add_vertical_fillet(id, {{"value", 100.0}, {"expr", nullptr}});
    REQUIRE_FALSE(corrected.contains("rejected_tree"));
    const std::string fid = corrected.at("id_map").at("$0");
    CHECK(fillet_status(corrected, fid).at("adjustment") == "upper");
}

TEST_CASE("fillet expression keeps its input while effective state follows geometry and equations") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "expression-fillet.step+";
    const std::string box = doc_tree(id).at("tree").at("features").at(0).at("id");
    doc_apply_ops(id, -1, json::array({{{"op", "eq_set"}, {"name", "R"}, {"expr", "100"}}}), false);
    const json first = add_vertical_fillet(id, {{"value", 100.0}, {"expr", "R"}});
    INFO(first.dump());
    REQUIRE_FALSE(first.contains("rejected_tree"));
    const std::string fid = first.at("id_map").at("$0");
    const auto& f0 = feature_with_id(first.at("tree"), fid);
    const double r0 = fillet_status(first, fid).at("effective").at("radius").get<double>();
    CHECK(f0.at("params").at("radius").at("expr") == "R");
    CHECK(f0.at("data").at("fillet_effective").at("requested").at("radius") == 100.0);
    CHECK(f0.at("data").at("fillet_effective").at("effective").at("radius").get<double>() == Approx(r0));
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, r0)).epsilon(1e-4));

    const json narrower = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", box}, {"params", {{"width", {{"value", 16.0}, {"expr", nullptr}}}}}},
    }), false);
    INFO(narrower.dump());
    REQUIRE_FALSE(narrower.contains("rejected_tree"));
    const auto& f1 = feature_with_id(narrower.at("tree"), fid);
    const double r1 = fillet_status(narrower, fid).at("effective").at("radius").get<double>();
    CHECK(r1 < r0);
    CHECK(f1.at("params").at("radius").at("expr") == "R");
    CHECK(f1.at("data").at("fillet_effective").at("requested").at("radius") == 100.0);
    CHECK(f1.at("data").at("fillet_effective").at("effective").at("radius").get<double>() == Approx(r1));
    doc_save(id, path.string());
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(16, r1)).epsilon(1e-4));
    const auto before_adjusted_open = compile_cache_stats();
    const json adjusted_open = doc_open(path.string());
    CHECK(adjusted_open.at("cache_hit") == true);
    CHECK(executed_since(before_adjusted_open) == 0);
    CHECK(feature_with_id(adjusted_open.at("tree"), fid).at("data").at("fillet_effective")
              .at("effective").at("radius").get<double>() == Approx(r1));
    CHECK(adjusted_open.at("volume").get<double>() == Approx(narrower.at("volume").get<double>()));
    CHECK(exact_doc_volume(adjusted_open.at("doc_id").get<std::string>()) ==
          Approx(rounded_box_volume(16, r1)).epsilon(1e-4));
    REQUIRE(doc_close(adjusted_open.at("doc_id")));

    const json valid = doc_apply_ops(id, -1, json::array({
        {{"op", "eq_set"}, {"name", "R"}, {"expr", "1"}},
    }), false);
    REQUIRE_FALSE(valid.contains("rejected_tree"));
    const auto& f2 = feature_with_id(valid.at("tree"), fid);
    CHECK(f2.at("params").at("radius").at("expr") == "R");
    CHECK_FALSE((f2.contains("data") && f2.at("data").contains("fillet_effective")));
    CHECK(fillet_status(valid, fid).at("effective").at("radius").get<double>() == Approx(1.0));
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(16, 1.0)).epsilon(1e-4));
    const json undone = doc_undo(id);
    CHECK(feature_with_id(undone.at("tree"), fid).at("data").at("fillet_effective")
              .at("effective").at("radius").get<double>() == Approx(r1));
    CHECK(undone.at("volume").get<double>() == Approx(narrower.at("volume").get<double>()));
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(16, r1)).epsilon(1e-4));
    const json redone = doc_redo(id);
    CHECK_FALSE((feature_with_id(redone.at("tree"), fid).contains("data") &&
                 feature_with_id(redone.at("tree"), fid).at("data").contains("fillet_effective")));
    CHECK(redone.at("volume").get<double>() == Approx(valid.at("volume").get<double>()));
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(16, 1.0)).epsilon(1e-4));
    const json rebuilt = doc_rebuild(id);
    CHECK(fillet_status(rebuilt, fid).at("effective").at("radius").get<double>() == Approx(1.0));
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    const auto before = compile_cache_stats();
    const json reopened = doc_open(path.string());
    CHECK(reopened.at("cache_hit") == true);
    CHECK(executed_since(before) == 0);
    CHECK(feature_with_id(reopened.at("tree"), fid).at("params").at("radius").at("expr") == "R");
    CHECK(reopened.at("volume").get<double>() == Approx(valid.at("volume").get<double>()));
    CHECK(exact_doc_volume(reopened.at("doc_id").get<std::string>()) ==
          Approx(rounded_box_volume(16, 1.0)).epsilon(1e-4));
    REQUIRE(doc_close(reopened.at("doc_id")));
}

TEST_CASE("mixed variable fillet endpoints stabilize before their state and geometry are saved") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "variable-fillet.step+";
    doc_apply_ops(id, -1, json::array({{{"op", "eq_set"}, {"name", "End"}, {"expr", "2"}}}), false);
    const json result = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Variable"},
            {"params", {{"type", "variable"}, {"radius", {{"value", 100.0}, {"expr", nullptr}}},
                        {"radius2", {{"value", 2.0}, {"expr", "End"}}}}},
            {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}, {"count", 1}}}}}}}},
    }), false);
    INFO(result.dump());
    REQUIRE_FALSE(result.contains("rejected_tree"));
    const std::string fid = result.at("id_map").at("$0");
    const auto& status = fillet_status(result, fid);
    const double effective = status.at("effective").at("radius").get<double>();
    const double end = status.at("effective").at("radius2").get<double>();
    CHECK(status.at("requested").at("radius") == 100.0);
    CHECK(status.at("requested").at("radius2") == 2.0);
    CHECK(status.at("selected_edges") == 1);
    CHECK(status.at("covered_edges") == 1);
    REQUIRE(effective > 0.0);
    CHECK(effective < 100.0);
    CHECK(end == Approx(2.0));
    const auto& feature = feature_with_id(result.at("tree"), fid);
    CHECK(feature.at("params").at("radius").at("value").get<double>() == Approx(effective));
    CHECK(feature.at("params").at("radius2").at("expr") == "End");
    const auto independent = compile_document(result.at("tree"), {{"End", 2.0}});
    REQUIRE(independent.ok);
    CHECK(independent.volume == Approx(result.at("volume").get<double>()).epsilon(1e-6));
    const json rebuilt = doc_rebuild(id);
    CHECK(fillet_status(rebuilt, fid).at("effective").at("radius").get<double>() == Approx(effective));
    CHECK(rebuilt.at("volume").get<double>() == Approx(result.at("volume").get<double>()));
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    const auto before = compile_cache_stats();
    const json opened = doc_open(path.string());
    CHECK(opened.at("cache_hit") == true);
    CHECK(executed_since(before) == 0);
    CHECK(feature_with_id(opened.at("tree"), fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    CHECK(feature_with_id(opened.at("tree"), fid).at("params").at("radius2").at("expr") == "End");
    CHECK(opened.at("volume").get<double>() == Approx(result.at("volume").get<double>()));
    REQUIRE(doc_close(opened.at("doc_id")));
}

TEST_CASE("stale fillet epoch rebuilds once without rewriting authored archive members") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "old-fillet.step+";
    const json first = add_vertical_fillet(id, {{"value", 2.0}, {"expr", nullptr}});
    REQUIRE_FALSE(first.contains("rejected_tree"));
    const std::string fid = first.at("id_map").at("$0");
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    rewrite_container(path, [&](StepPlusDoc& stored) {
        auto& feature = stored.doc["features"][1];
        feature["params"]["radius"]["value"] = 100.0;
        feature["data"] = {{"custom", "retained"}};
        auto header = json::parse(stored.extra.at("cache.json"));
        header["engine"] = "chudware-geomcache/19;occt=" OCC_VERSION_STRING;
        header["doc_hash"] = stepplus_doc_hash(stored.doc);
        stored.extra["cache.json"] = header.dump();
        auto& checkpoint = stored.extra.at("cache.ckpt");
        const std::string current = stepplus_cache_engine_key();
        const auto pos = checkpoint.find(current);
        REQUIRE(pos != std::string::npos);
        // Same length as the current key: the checkpoint's CBOR string header stays valid.
        checkpoint.replace(pos, current.size(), "chudware-geomcache/19;occt=" OCC_VERSION_STRING);
        stored.extra["notes/user.txt"] = "do not replace";
    });
    const auto authored = zip_members(path);
    const auto before = compile_cache_stats();
    const json cold = doc_open(path.string());
    INFO(cold.dump());
    CHECK(cold.at("cache_hit") == false);
    CHECK(cold.at("cache_miss_reason") == "engine_key");
    CHECK(cold.at("cache").at("checkpoints").at("reason") == "engine_key");
    // The build is written back behind the reply (contracts/stepplus.md §17).
    CHECK(cold.at("cache").at("writeback").at("reason") == "scheduled");
    drain_background_tasks();
    CHECK(executed_since(before) > 0);
    const double effective = feature_with_id(cold.at("tree"), fid).at("params").at("radius")
                                 .at("value").get<double>();
    REQUIRE(effective > 0.0);
    CHECK(effective <= 12.0 + 1e-5);
    CHECK(feature_with_id(cold.at("tree"), fid).at("data").at("custom") == "retained");
    CHECK(exact_doc_volume(cold.at("doc_id").get<std::string>()) ==
          Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    REQUIRE(doc_close(cold.at("doc_id")));
    const auto rewritten = zip_members(path);
    for (const char* name : {"document.json", "meta.json", "thumbnail.png", "notes/user.txt"})
        CHECK(rewritten.at(name) == authored.at(name));
    const auto warm_before = compile_cache_stats();
    const json warm = doc_open(path.string());
    INFO(warm.dump());
    CHECK(warm.at("cache_hit") == true);
    CHECK(warm.at("warm") == true);
    CHECK(executed_since(warm_before) == 0);
    CHECK(feature_with_id(warm.at("tree"), fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    CHECK(warm.at("volume").get<double>() == Approx(cold.at("volume").get<double>()));
    const std::string warm_id = warm.at("doc_id");
    CHECK(exact_doc_volume(warm_id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    doc_save(warm_id, path.string());
    REQUIRE(doc_close(warm_id));
    const auto explicitly_saved = stepplus_open(path.string());
    CHECK(feature_with_id(explicitly_saved.doc, fid).at("params").at("radius").at("value")
              .get<double>() == Approx(effective));
    CHECK(explicitly_saved.extra.at("notes/user.txt") == "do not replace");
}

TEST_CASE("fillet correction applies to the active configuration override, not its base input") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "configured-fillet.step+";
    const json first = add_vertical_fillet(id, {{"value", 2.0}, {"expr", nullptr}});
    REQUIRE_FALSE(first.contains("rejected_tree"));
    const std::string fid = first.at("id_map").at("$0");
    doc_config_add(id, "WideRadius", nullptr);
    doc_config_set_override(id, "WideRadius", fid, "radius",
                            {{"value", 100.0}, {"expr", nullptr}}, false);
    const json before_activate = doc_tree(id);
    const json active = doc_config_activate(id, "WideRadius");
    INFO(active.dump());
    const auto& status = fillet_status(active, fid);
    const double effective = status.at("effective").at("radius").get<double>();
    CHECK(status.at("requested").at("radius") == 100.0);
    REQUIRE(effective > 0.0);
    REQUIRE(effective <= 12.0 + 1e-5);
    CHECK(feature_with_id(active.at("tree"), fid).at("params").at("radius").at("value") == 2.0);
    const std::string key = fid + ".radius";
    bool found = false;
    for (const auto& config : active.at("tree").at("configurations"))
        if (config.at("name") == "WideRadius") {
            found = true;
            CHECK(config.at("param_overrides").at(key).at("value").get<double>() == Approx(effective));
        }
    REQUIRE(found);
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    const json before_bad_override = doc_tree(id);
    // Unknown names are rejected by document validation before a compile is attempted.
    try {
        doc_config_set_override(
            id, "WideRadius", fid, "radius", {{"value", 2.0}, {"expr", "missing_variable"}}, false);
        FAIL("invalid configuration override must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "invalid_op");
        CHECK(error.detail.at("errors").is_array());
        CHECK_FALSE(error.detail.at("errors").empty());
    }
    CHECK(doc_tree(id) == before_bad_override);
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));

    // This expression is schema-valid but fails during the candidate rebuild.
    const json bad_override = doc_config_set_override(
        id, "WideRadius", fid, "radius", {{"value", 2.0}, {"expr", "1/0"}}, false);
    REQUIRE(bad_override.contains("rejected_tree"));
    CHECK(bad_override.at("revision") == before_bad_override.at("revision"));
    CHECK(bad_override.at("tree") == before_bad_override.at("tree"));
    CHECK(bad_override.at("id_map").empty());
    const auto& bad_status = bad_override.at("rebuild").at("feature_status").back();
    CHECK_FALSE(bad_status.at("ok").get<bool>());
    CHECK_FALSE(bad_status.at("error").get<std::string>().empty());
    CHECK(bad_override.at("tess") == active.at("tess"));
    CHECK(bad_override.at("volume").get<double>() == Approx(active.at("volume").get<double>()));
    CHECK(doc_tree(id) == before_bad_override);
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    const json undo_activation = doc_undo(id);
    CHECK(undo_activation.at("tree") == before_activate.at("tree"));
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, 2.0)).epsilon(1e-4));
    const json redo_activation = doc_redo(id);
    CHECK(redo_activation.at("tree") == active.at("tree"));
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    const json normal = doc_config_activate(id, "Default");
    CHECK(normal.at("tree").at("active_configuration") == "Default");
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, 2.0)).epsilon(1e-4));
    const json restored = doc_config_activate(id, "WideRadius");
    CHECK(restored.at("volume").get<double>() == Approx(active.at("volume").get<double>()));
    doc_save(id, path.string());
    CHECK(exact_doc_volume(id) == Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    REQUIRE(doc_close(id));
    const auto before = compile_cache_stats();
    const json opened = doc_open(path.string());
    CHECK(opened.at("cache_hit") == true);
    CHECK(executed_since(before) == 0);
    CHECK(opened.at("volume").get<double>() == Approx(active.at("volume").get<double>()));
    CHECK(feature_with_id(opened.at("tree"), fid).at("params").at("radius").at("value") == 2.0);
    CHECK(exact_doc_volume(opened.at("doc_id").get<std::string>()) ==
          Approx(rounded_box_volume(24, effective)).epsilon(1e-4));
    REQUIRE(doc_close(opened.at("doc_id")));
}

TEST_CASE("persisted build state: a saved part reopens warm and its first op executes no feature") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "warm.step+";
    const json saved = doc_save(id, path.string());
    const json& cache = saved.at("cache");
    INFO(saved.dump());
    CHECK(cache.at("written") == true);
    CHECK(has_entry(cache, "cache.ckpt"));
    CHECK(has_entry(cache, "cache.brep"));
    CHECK(cache.at("checkpoints").at("written") == true);
    CHECK(cache.at("checkpoints").at("full_result") == true);
    CHECK(cache.at("checkpoints").at("checkpoints_written") == 3);
    REQUIRE(doc_close(id));

    const json before = compile_cache_stats();
    const json opened = doc_open(path.string());
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_hit") == true);
    CHECK(opened.at("warm") == true);
    CHECK_FALSE(opened.contains("cache_miss_reason"));
    CHECK(opened.at("cache").at("hydrated_from") == "cache.ckpt");
    CHECK(opened.at("volume").get<double>() == Approx(kThreeBoxVolume));
    const std::string nid = opened.at("doc_id").get<std::string>();

    // The first activate (tab switch) and even a forced rebuild serve the restored build.
    const json activated = doc_activate(nid);
    CHECK(activated.at("rebuild").at("doc_status").at("features_executed") == 0);
    const json rebuilt = doc_rebuild(nid);
    CHECK(rebuilt.at("rebuild").at("doc_status").at("features_executed") == 0);
    CHECK(rebuilt.at("volume").get<double>() == Approx(kThreeBoxVolume));
    CHECK(executed_since(before) == 0);

    // An unedited re-save writes the same checkpoints back without a compile.
    const json resaved = doc_save(nid, path.string());
    CHECK(resaved.at("cache").at("checkpoints").at("written") == true);
    CHECK(executed_since(before) == 0);
    REQUIRE(doc_close(nid));
}

TEST_CASE("persisted build state: a part saved at a non-default display tier reopens warm at it") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "draft.step+";
    doc_set_display_quality(id, "draft");
    REQUIRE(doc_save(id, path.string()).at("cache").at("written") == true);
    REQUIRE(doc_close(id));

    const json before = compile_cache_stats();
    const json opened = doc_open(path.string(), false, false, false, false, {}, nullptr, "draft");
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_hit") == true);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("display_quality") == "draft");
    const std::string nid = opened.at("doc_id").get<std::string>();
    // The GUI re-applies its persisted tier to every tab; the current tier keeps the build.
    const json reapplied = doc_set_display_quality(nid, "draft");
    CHECK(reapplied.at("rebuild").at("doc_status").at("features_executed") == 0);
    CHECK(executed_since(before) == 0);
    CHECK(reapplied.at("volume").get<double>() == Approx(kThreeBoxVolume));
    REQUIRE(doc_close(nid));

    CHECK_THROWS_AS(doc_open(path.string(), false, false, false, false, {}, nullptr, "ultra"), OpError);
}

TEST_CASE("persisted build state: editing the last feature after reopen executes only the tail") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "tail.step+";
    doc_save(id, path.string());
    const std::string last = doc_tree(id).at("tree").at("features").back().at("id");
    REQUIRE(doc_close(id));

    const json opened = doc_open(path.string());
    REQUIRE(opened.at("warm") == true);
    const std::string nid = opened.at("doc_id").get<std::string>();
    const json before = compile_cache_stats();
    const json edited = doc_apply_ops(nid, -1, json::array({
        {{"op", "edit_feature"}, {"id", last},
         {"params", {{"length", {{"value", 16}, {"expr", nullptr}}}}}},
    }), false);
    INFO(edited.at("rebuild").dump());
    CHECK(edited.at("rebuild").at("doc_status").at("features_executed") == 1);
    CHECK(edited.at("rebuild").at("doc_status").at("features_reused") == 2);
    CHECK(executed_since(before) == 1);
    CHECK(edited.at("volume").get<double>() == Approx(40.0 * 24.0 * 12.0 + 1000.0 + 16.0 * 8.0 * 8.0));
    REQUIRE(doc_close(nid));
}

TEST_CASE("persisted build state: a changed document hash is a reported miss") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "renamed.step+";
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    // Edited outside Chudware (here: a rename), so the saved display cache no longer
    // describes document.json byte for byte.
    rewrite_container(path, [](StepPlusDoc& stored) { stored.doc["name"] = "RenamedOutside"; });

    const json before = compile_cache_stats();
    const json opened = doc_open(path.string());
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("cache_miss_reason") == "doc_hash");
    // The features are unchanged, so the content-addressed checkpoints still serve the
    // build: the miss is reported, yet no feature re-executes.
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(executed_since(before) == 0);
    CHECK(opened.at("volume").get<double>() == Approx(kThreeBoxVolume));
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
}

TEST_CASE("persisted build state: a file saved before cache.ckpt still opens warm from cache.brep") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "legacy.step+";
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    rewrite_container(path, [](StepPlusDoc& stored) { stored.extra.erase("cache.ckpt"); });

    const json before = compile_cache_stats();
    const json opened = doc_open(path.string());
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_hit") == true);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("hydrated_from") == "cache.brep");
    CHECK(opened.at("cache").at("checkpoints").at("reason") == "absent");
    const std::string nid = opened.at("doc_id").get<std::string>();
    // Activation, picking and edge expansion read the hydrated compile.
    const json activated = doc_activate(nid);
    CHECK(activated.at("rebuild").at("doc_status").at("features_executed") == 0);
    CHECK(activated.at("volume").get<double>() == Approx(kThreeBoxVolume));
    CHECK(activated.at("tess").at("bodies").size() == 3);
    CHECK_FALSE(doc_face_edges(nid, 1, 1).at("edges").empty());
    CHECK(doc_tessellate_bodies(nid).size() == 3);
    CHECK(doc_query(nid, {{"of", "face"}, {"body_id", 1}}).at("count").get<int>() > 0);
    CHECK(doc_eval_mass(nid, 0).is_object());
    CHECK(executed_since(before) == 0);
    REQUIRE(doc_close(nid));
}

TEST_CASE("persisted build state: an inadmissible cache entry is a reported skip, never a failed open") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "padded.step+";
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    // A cache.json whose deflate ratio exceeds the reader's bound: before, the archive
    // pre-scan rejected the whole document; now only the cache entry is skipped.
    rewrite_container(path, [](StepPlusDoc& stored) {
        json header = json::parse(stored.extra.at("cache.json"));
        header["padding"] = std::string(8u * 1024u * 1024u, ' ');
        stored.extra["cache.json"] = header.dump();
    });
    write_zip_members(path, zip_members(path), MZ_DEFAULT_LEVEL);  // a save would store it

    const json before = compile_cache_stats();
    json opened;
    REQUIRE_NOTHROW(opened = doc_open(path.string()));
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("cache_miss_reason") == "budget");
    CHECK(opened.at("cache").at("entries").at("cache.json") == "skipped:compression_ratio");
    CHECK(opened.at("warm") == true);  // the admitted checkpoints still carry the build
    CHECK(executed_since(before) == 0);
    CHECK(opened.at("volume").get<double>() == Approx(kThreeBoxVolume));
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
}

TEST_CASE("a corrected fillet is not built again at the radius the search found") {
    using namespace chudware::doc;
    const auto part = [](double radius) {
        return json{{"features", json::array({
            json{{"id", "stock"}, {"type", "box"}, {"length", 40.0}, {"width", 30.0}, {"height", 20.0}},
            json{{"id", "round"}, {"type", "fillet"}, {"body", "stock"}, {"radius", radius},
                 {"edges", {{"of", "edge"}, {"parallel", "z"}}}}})}};
    };
    auto cache = make_compile_cache();
    const CompileResult searched = compile_document(part(100.0), json::object(), cache.get());
    REQUIRE(searched.ok);
    const json report = searched.statuses.back().data.at("fillet");
    const double effective = report.at("effective").at("radius").get<double>();
    REQUIRE(report.at("adjustment") == "upper");

    const CompileResult again = compile_document(part(effective), json::object(), cache.get());
    REQUIRE(again.ok);
    CHECK(again.shapes.at(0).IsSame(searched.shapes.at(0)));
    CHECK(again.owner_map == searched.owner_map);
    const CompileResult afresh = compile_document(part(effective), json::object());
    REQUIRE(afresh.ok);
    CHECK_FALSE(afresh.shapes.at(0).IsSame(searched.shapes.at(0)));
    CHECK(again.owner_map == afresh.owner_map);
    CHECK(again.volume == afresh.volume);
    CHECK(again.statuses.back().data == afresh.statuses.back().data);
    CHECK(again.statuses.back().warning == afresh.statuses.back().warning);

    const CompileResult other = compile_document(part(effective * 0.5), json::object(), cache.get());
    REQUIRE(other.ok);
    CHECK_FALSE(other.shapes.at(0).IsSame(searched.shapes.at(0)));
}

TEST_CASE("failed cold open exposes no standalone tools and preserves its authored archive") {
    using namespace chudware::doc;
    const json tree = boolean_tool_tree(true);
    AppearanceFiles files(tree.at("id").get<std::string>());
    const auto path = files.dir / "incomplete.step+";
    const auto save_as = files.dir / "refused.step+";
    auto prefix_cache = make_compile_cache();
    const CompileResult diagnostic = compile_document(tree, json::object(), prefix_cache.get());
    REQUIRE_FALSE(diagnostic.ok);
    REQUIRE(diagnostic.shapes.size() == 2);  // base + unconsumed boolean tool
    std::map<std::string, std::string> entries = {{"future/source-evidence", "keep"}};
    bool has_prefix = false;
    SUBCASE("no saved geometry") {}
    SUBCASE("signed prefix checkpoints only") {
        json report;
        const auto blob = compile_cache_encode(*prefix_cache, tree, json::object(),
                                                ::geom::DisplayQuality::Fine,
                                                stepplus_cache_engine_key(), stepplus_doc_hash(tree),
                                                std::size_t(1) << 30, report).str();
        REQUIRE_FALSE(blob.empty());
        CHECK(report.at("full_result") == false);
        entries["cache.ckpt"] = blob;
        has_prefix = true;
    }
    stepplus_save(tree, path.string(), entries);
    const auto original = file_bytes(path);

    const json opened = doc_open(path.string());
    INFO(opened.dump());
    CHECK(opened.at("cache_hit") == false);
    if (has_prefix) {
        CHECK(opened.at("cache").at("checkpoints").at("restored") == true);
        CHECK(opened.at("cache").at("checkpoints").at("full_result") == false);
        CHECK(opened.at("cache").at("features_executed") == 1);
    }
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("geometry_state") == "incomplete");
    CHECK(opened.at("rebuild").at("ok") == false);
    CHECK(opened.at("rebuild").at("feature_status").back().at("id") == "f91");
    CHECK(opened.at("rebuild").at("feature_status").back().at("ok") == false);
    CHECK(opened.at("tess").at("bodies").empty());
    CHECK(opened.at("cache").at("writeback").at("written") == false);
    CHECK(opened.at("cache").at("writeback").at("reason") == "feature_failed");
    CHECK(file_bytes(path) == original);
    const std::string id = opened.at("doc_id");
    CHECK_FALSE(session_dirty(id));
    CHECK(doc_activate(id).at("geometry_state") == "incomplete");
    CHECK(doc_rebuild(id).at("tess").at("bodies").empty());
    CHECK(doc_tessellate_bodies(id).empty());
    CHECK_THROWS_AS(doc_query(id, {{"of", "face"}}), OpError);
    CHECK_THROWS_AS(doc_eval_mass(id, 0), OpError);
    CHECK_THROWS_AS(doc_export_step(id, (files.dir / "bad.step").string()), OpError);
    CHECK_THROWS_AS(doc_save(id, path.string()), OpError);
    CHECK_THROWS_AS(doc_save(id, save_as.string(), true), OpError);
    CHECK_FALSE(std::filesystem::exists(save_as));
    CHECK(file_bytes(path) == original);
    CHECK_FALSE(session_dirty(id));

    // A detached/drag-drop-style open has the same failure semantics and no writeback.
    const json detached = doc_open(path.string(), false, true);
    CHECK(detached.at("rebuild").at("ok") == false);
    CHECK(detached.at("geometry_state") == "incomplete");
    CHECK(detached.at("tess").at("bodies").empty());
    CHECK(file_bytes(path) == original);
    REQUIRE(doc_close(detached.at("doc_id")));

    const json before = doc_tree(id);
    const std::string base = before.at("tree").at("features").at(0).at("id");
    const json rejected = doc_apply_ops(id, before.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", base}, {"params", {{"length", 42.0}}}}
    }), false);
    CHECK(rejected.contains("rejected_tree"));
    CHECK(rejected.at("revision") == before.at("revision"));
    CHECK(doc_tree(id) == before);
    CHECK_FALSE(session_dirty(id));

    const json repaired = doc_apply_ops(id, before.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", "f91"},
         {"refs", {{"tools", json::array({"f90"})}}}}
    }), false);
    INFO(repaired.dump());
    REQUIRE_FALSE(repaired.contains("rejected_tree"));
    REQUIRE(repaired.at("rebuild").at("ok") == true);
    CHECK(repaired.at("geometry_state") == "current");
    CHECK(repaired.at("tess").at("bodies").size() == 1);
    CHECK(session_dirty(id));
    CHECK(doc_save(id, path.string()).at("cache").at("written") == true);
    REQUIRE(doc_close(id));
    const json before_warm = compile_cache_stats();
    const json reopened = doc_open(path.string());
    CHECK(reopened.at("cache_hit") == true);
    CHECK(reopened.at("warm") == true);
    CHECK(reopened.at("rebuild").at("ok") == true);
    CHECK(reopened.at("cache_trust") == "verified");
    CHECK(reopened.at("cache").at("features_executed") == 0);
    CHECK(reopened.at("rebuild").at("doc_status").at("features_executed") == 0);
    CHECK(executed_since(before_warm) == 0);
    REQUIRE(doc_close(reopened.at("doc_id")));
}

TEST_CASE("failed rebuild retains full saved state without certifying it as current") {
    using namespace chudware::doc;
    const json valid = boolean_tool_tree(false);
    AppearanceFiles files(valid.at("id").get<std::string>());
    const auto path = files.dir / "last-good.step+";
    stepplus_save(valid, path.string(), {{"future/source-evidence", "keep"}});
    const json initial = doc_open(path.string());
    REQUIRE(initial.at("rebuild").at("ok") == true);
    REQUIRE(initial.at("cache").at("writeback").at("reason") == "scheduled");
    drain_background_tasks();
    REQUIRE(doc_close(initial.at("doc_id")));
    auto entries = zip_members(path);
    for (const char* name : {"geometry.step", "cache.json", "cache.aicm", "cache.brep", "cache.ckpt"})
        REQUIRE(entries.count(name) == 1);
    json broken = json::parse(entries.at("document.json"));
    broken["features"].back()["refs"]["tools"] = json::array({"f999"});
    broken["appearances"]["b1"] = json::array({1.0, 0.0, 0.0});
    // Authenticate the container as read, while retaining the old solved cache
    // under its original document hash. It is a stale display, not this solve.
    stepplus_save(broken, path.string(), entries);
    const auto original = file_bytes(path);
    const auto original_members = zip_members(path);
    const json opened = doc_open(path.string());
    INFO(opened.dump());
    CHECK(opened.at("cache_miss_reason") == "doc_hash");
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("rebuild").at("ok") == false);
    CHECK(opened.at("geometry_state") == "last_good");
    CHECK(opened.at("cache").at("last_good_from") == "cache.brep");
    CHECK(opened.at("tess").at("bodies").size() == 1);
    CHECK(opened.at("tess").at("bodies") ==
          json::parse(entries.at("cache.json")).at("response").at("tess").at("bodies"));
    CHECK(opened.at("cache").at("writeback").at("written") == false);
    CHECK(opened.at("cache").at("writeback").at("reason") == "feature_failed");
    CHECK(file_bytes(path) == original);
    const std::string id = opened.at("doc_id");
    CHECK(doc_activate(id).at("geometry_state") == "last_good");
    CHECK(doc_tessellate_bodies(id).empty());
    CHECK_THROWS_AS(doc_query(id, {{"of", "face"}}), OpError);
    CHECK_THROWS_AS(doc_save(id, path.string()), OpError);
    CHECK(file_bytes(path) == original);
    CHECK(zip_members(path) == original_members);

    const auto stamp = stepplus_file_stamp(path.string());
    const auto hash = stepplus_doc_hash(broken);
    const auto refused = stepplus_write_build_state(
        path.string(), stamp, hash, {{"cache.ckpt", "partial prefix"}});
    CHECK_FALSE(refused.written);
    CHECK(refused.reason == "incomplete_build_state");
    json false_header = json::parse(entries.at("cache.json"));
    false_header["doc_hash"] = hash;
    false_header["response"]["rebuild"]["feature_status"].back()["ok"] = false;
    const auto dishonest = stepplus_write_build_state(
        path.string(), stamp, hash, {{"cache.json", false_header.dump()}});
    CHECK_FALSE(dishonest.written);
    CHECK(dishonest.reason == "incomplete_build_state");
    CHECK(file_bytes(path) == original);
    REQUIRE(doc_close(id));
}

TEST_CASE("failed verification retains the saved warm display and failed history evidence") {
    using namespace chudware::doc;
    const json valid = boolean_tool_tree(false);
    AppearanceFiles files(valid.at("id").get<std::string>());
    const auto path = files.dir / "foreign-failed.step+";
    stepplus_save(valid, path.string(), {});
    const json initial = doc_open(path.string());
    REQUIRE(initial.at("rebuild").at("ok") == true);
    REQUIRE(doc_close(initial.at("doc_id")));
    auto entries = zip_members(path);
    json broken = json::parse(entries.at("document.json"));
    broken["features"].back()["refs"]["tools"] = json::array({"f999"});
    broken["appearances"]["b1"] = json::array({1.0, 0.0, 0.0});
    entries["document.json"] = broken.dump();
    json header = json::parse(entries.at("cache.json"));
    header["doc_hash"] = stepplus_doc_hash(broken);
    entries["cache.json"] = header.dump();
    entries.erase("cache.ckpt");
    entries.erase("cache.provenance");
    SUBCASE("B-rep and display") {}
    SUBCASE("display without B-rep") { entries.erase("cache.brep"); }
    write_zip_members(path, entries);
    const auto original = file_bytes(path);

    struct SinkGuard { ~SinkGuard() { set_cache_refresh_sink({}); } } guard;
    auto promise = std::make_shared<std::promise<json>>();
    auto refreshed = promise->get_future();
    set_cache_refresh_sink([promise](const std::string&, const json& result) {
        promise->set_value(result);
    });
    const json opened = doc_open(path.string());
    REQUIRE(opened.at("cache_hit") == true);
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("cache_verification_pending") == true);
    const std::string id = opened.at("doc_id");
    // If verification is still in flight, an explicit save must independently
    // refuse rather than promote the unverified display or mutate the archive.
    CHECK_THROWS_AS(doc_save(id, path.string()), OpError);
    CHECK(file_bytes(path) == original);
    REQUIRE(refreshed.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    const json failed = refreshed.get();
    INFO(failed.dump());
    CHECK(failed.at("cache_verification").at("completed") == false);
    CHECK(failed.at("cache_verification").at("error") == "feature_failed");
    CHECK(failed.at("cache_trust") == "unverified");
    CHECK(failed.at("rebuild").at("ok") == false);
    CHECK(failed.at("geometry_state") == "last_good");
    CHECK(failed.at("tess").at("bodies").size() == 1);
    CHECK(failed.at("tess").at("bodies") == opened.at("tess").at("bodies"));
    CHECK(file_bytes(path) == original);
    CHECK(doc_activate(id).at("geometry_state") == "last_good");
    CHECK(doc_tessellate_bodies(id).empty());
    CHECK_THROWS_AS(doc_save(id, path.string()), OpError);
    CHECK(file_bytes(path) == original);
    REQUIRE(doc_close(id));
}

TEST_CASE("assemblies reject failed component history without using standalone tools") {
    using namespace chudware::doc;
    const json broken = boolean_tool_tree(true);
    AppearanceFiles files(broken.at("id").get<std::string>());
    const auto bad_path = files.dir / "broken-component.step+";
    stepplus_save(broken, bad_path.string(), {{"future/evidence", "unchanged"}});
    const auto original = file_bytes(bad_path);
    const std::string good = make_box_doc();
    const auto good_path = files.dir / "good-component.step+";
    doc_save(good, good_path.string());
    REQUIRE(doc_close(good));
    std::string live;
    SUBCASE("file-backed component") {}
    SUBCASE("dirty live component") {
        live = doc_open(bad_path.string()).at("doc_id").get<std::string>();
        doc_set_meta(live, "recovery-test", true);
    }
    const std::string assembly = doc_new("assembly", "FailedSourceAssembly").at("doc_id");
    const json result = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", good_path.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", bad_path.string()}}}, {"fixed", true}}
    }), false);
    INFO(result.dump());
    const auto& components = result.at("rebuild").at("components");
    REQUIRE(components.size() == 2);
    CHECK(components[0].at("ok") == true);
    CHECK(components[1].at("ok") == false);
    CHECK(components[1].at("error").get<std::string>().find("f91") != std::string::npos);
    CHECK(result.at("tess").at("bodies").size() == 1);
    CHECK(doc_tessellate_bodies(assembly).size() == 1);
    CHECK_THROWS_AS(doc_export_step(assembly, (files.dir / "bad-assembly.step").string()), OpError);
    CHECK(file_bytes(bad_path) == original);
    REQUIRE(doc_close(assembly));
    if (!live.empty()) REQUIRE(doc_close(live));
    CHECK(file_bytes(bad_path) == original);
}

TEST_CASE("compile cache: edits behind the rollback bar keep downstream meshes without piling up") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    json tree = doc_tree(id).at("tree");
    REQUIRE(doc_close(id));
    auto cache = make_compile_cache();
    REQUIRE(compile_document(tree, json::object(), cache.get()).ok);
    REQUIRE(compile_cache_body_count(*cache) == 3);
    tree["rollback_after"] = tree["features"][0]["id"];
    for (int i = 1; i <= 8; ++i) {
        const double length = 40.0 + i;
        tree["features"][0]["params"]["length"] = length;
        const auto rolled = compile_document(tree, json::object(), cache.get());
        REQUIRE(rolled.ok);
        CHECK(rolled.volume == Approx(length * 24.0 * 12.0));
        CHECK(compile_cache_body_count(*cache) <= 4);  // the full compile's three + this one
    }
    tree.erase("rollback_after");
    const json before = compile_cache_stats();
    const auto full = compile_document(tree, json::object(), cache.get());
    REQUIRE(full.ok);
    CHECK(full.volume == Approx(48.0 * 24.0 * 12.0 + 1000.0 + 512.0));
    CHECK(compile_cache_stats().at("bodies_reused").get<long long>() -
              before.at("bodies_reused").get<long long>() == 3);
    CHECK(compile_cache_body_count(*cache) == 3);
}

TEST_CASE("persisted build state: long histories stream and restore in either CBOR map order") {
    using namespace chudware::doc;
    const auto quality = ::geom::DisplayQuality::Fine;
    const auto engine = stepplus_cache_engine_key();
    const json env = json::object();
    json tree;
    tree["features"] = json::array({
        {{"id", "base"}, {"type", "box"}, {"name", "Block"}, {"length", 10.0},
         {"width", 4.0}, {"height", 3.0}, {"mode", "new"}}});
    for (int i = 1; i <= 256; ++i) {
        const auto id = "p" + std::to_string(i);
        tree["features"].push_back({{"id", id}, {"type", "point"}, {"name", id},
                                    {"method", "coordinate"}, {"x", i}, {"y", 0}, {"z", 0}});
    }
    auto cache = make_compile_cache();
    const auto initial = compile_document(tree, env, cache.get(), quality);
    REQUIRE(initial.ok);
    json report;
    auto blob = compile_cache_encode(*cache, tree, env, quality, engine, "hash",
                                     std::size_t(1) << 30, report).str();
    REQUIRE(blob.size() > 8);
    REQUIRE(report.at("checkpoints_written") == 257);
    // A stock CBOR reader must see the same single document. Re-encoding
    // in sorted key order recreates the layout used by older builds.
    json decoded = json::from_cbor(blob.begin() + 8, blob.end());
    REQUIRE(decoded.at("snaps").size() == 257);
    std::string legacy = blob.substr(0, 8);
    json::to_cbor(decoded, legacy);
    CHECK(legacy.size() == blob.size());
    // Readers also accept indefinite-length CBOR maps.
    REQUIRE((static_cast<unsigned char>(legacy[8]) & 0xe0) == 0xa0);
    auto indefinite = legacy;
    indefinite[8] = static_cast<char>(0xbf);
    indefinite.push_back(static_cast<char>(0xff));
    for (const auto* bytes : {&blob, &legacy, &indefinite}) {
        auto restored = compile_cache_decode(*bytes, tree, env, quality, engine, &initial.aicm, report);
        REQUIRE(restored);
        CHECK(report.at("checkpoints") == 257);
        CHECK(report.at("full_result") == true);
        auto edit = tree;
        edit["features"].back()["x"] = -1;
        const auto updated = compile_document(edit, env, restored.get(), quality);
        REQUIRE(updated.ok);
        CHECK(updated.features_executed == 1);
        CHECK(updated.aicm == initial.aicm);
        CHECK(updated.owner_map == initial.owner_map);
    }
    for (const auto& broken : {blob.substr(0, blob.size() - 1), blob + "x",
                              legacy.substr(0, legacy.size() / 2), legacy + "x"}) {
        CHECK_FALSE(compile_cache_decode(broken, tree, env, quality, engine, &initial.aicm, report));
        CHECK(report.at("reason") == "decode_error");
    }
    auto& results = decoded.at("snaps").back().at("r");
    REQUIRE_FALSE(results.empty());
    const auto saved = results.front();
    for (const auto& invalid : {json::array({0}), json::array({0, 0, 0}),
                                json::array({0, "bad"}), json::array({-1, 0}),
                                json::array({uint64_t{1} << 32, 0})}) {
        results.front() = invalid;
        auto broken = blob.substr(0, 8);
        json::to_cbor(decoded, broken);
        CHECK_FALSE(compile_cache_decode(broken, tree, env, quality, engine, &initial.aicm, report));
        CHECK(report.at("reason") == "decode_error");
        broken[8] = static_cast<char>(0xbf);
        broken.push_back(static_cast<char>(0xff));
        CHECK_FALSE(compile_cache_decode(broken, tree, env, quality, engine, &initial.aicm, report));
        CHECK(report.at("reason") == "decode_error");
    }
    results.front() = saved;
    // Even an otherwise reusable block must not mask a duplicate at its edge.
    auto& names = decoded.at("snaps").back().at("sn");
    REQUIRE(names.size() == 257);
    names[32] = names[31];
    auto duplicate = blob.substr(0, 8);
    json::to_cbor(decoded, duplicate);
    CHECK_FALSE(compile_cache_decode(duplicate, tree, env, quality, engine, &initial.aicm, report));
    CHECK(report.at("reason") == "decode_error");
}

TEST_CASE("persisted build state: what checkpoints share is held once, and a save does not join it") {
    using namespace chudware::doc;
    const auto quality = ::geom::DisplayQuality::Fine;
    const json env = json::object();
    json tree;
    tree["schema"] = "aicad.part/1";
    tree["features"] = json::array({
        {{"id", "base"}, {"type", "box"}, {"name", "Block"}, {"length", 10.0},
         {"width", 4.0}, {"height", 3.0}, {"mode", "new"}}});
    for (int i = 1; i <= 256; ++i) {
        const auto id = "p" + std::to_string(i);
        tree["features"].push_back({{"id", id}, {"type", "point"}, {"name", id},
                                    {"method", "coordinate"}, {"x", i}, {"y", 0}, {"z", 0}});
    }
    auto cache = make_compile_cache();
    const auto built = compile_document(tree, env, cache.get(), quality);
    REQUIRE(built.ok);
    json report;
    LargeMembers large;
    large["cache.ckpt"] = compile_cache_encode(*cache, tree, env, quality,
                                               stepplus_cache_engine_key(), "hash",
                                               std::size_t(1) << 30, report);
    const auto& checkpoints = large.at("cache.ckpt");
    REQUIRE(report.at("checkpoints_written") == 257);
    std::vector<std::string_view> held = checkpoints.pieces();
    std::sort(held.begin(), held.end(), [](std::string_view a, std::string_view b) {
        return std::less<>()(a.data(), b.data());
    });
    std::size_t bytes = 0;
    const char* end = nullptr;
    for (const std::string_view piece : held) {
        const char* from = end && std::less<>()(piece.data(), end) ? end : piece.data();
        const char* to = piece.data() + piece.size();
        if (!std::less<>()(from, to)) continue;
        bytes += static_cast<std::size_t>(to - from);
        end = to;
    }
    INFO(bytes << " bytes held for " << checkpoints.size());
    CHECK(bytes * 2 < checkpoints.size());

    const auto mesh = built.aicm.shared();
    large["cache.aicm"] = chudware::util::BytePieces::lent(
        {reinterpret_cast<const char*>(mesh->data()), mesh->size()}, mesh);
    CHECK(large.at("cache.aicm").pieces().front().data() ==
          reinterpret_cast<const char*>(mesh->data()));

    // The same archive as from joined members, in the order of the names.
    AppearanceFiles files("pieces");
    std::map<std::string, std::string> extra{{"cache.brep", "b"}, {"notes/a.txt", "kept"}};
    const auto apart = files.dir / "apart.step+", joined = files.dir / "joined.step+";
    stepplus_save(tree, apart.string(), extra, nullptr, nullptr, nullptr, large);
    for (const auto& [name, data] : large) extra[name] = data.str();
    stepplus_save(tree, joined.string(), extra);
    CHECK(std::filesystem::file_size(apart) == std::filesystem::file_size(joined));
    const auto a = stepplus_open(apart.string()), b = stepplus_open(joined.string());
    CHECK(a.extra.at("cache.ckpt") == checkpoints.str());
    CHECK(a.extra == b.extra);
    CHECK(stepplus_cache_verified(a.doc, a.extra));

    // A part's mesh is read into the bytes the session keeps, and is still checked.
    std::vector<std::uint8_t> read;
    const auto part = stepplus_open(apart.string(), &read);
    CHECK(read == *mesh);
    CHECK_FALSE(part.extra.count("cache.aicm"));
    CHECK(stepplus_cache_verified(part.doc, part.extra, false, &read));
    read.back() ^= 1;
    CHECK_FALSE(stepplus_cache_verified(part.doc, part.extra, false, &read));
}

TEST_CASE("checkpoint tools and duplicate names follow the restored prefix across moves") {
    using namespace chudware::doc;
    const auto quality = ::geom::DisplayQuality::Fine;
    const auto engine = stepplus_cache_engine_key();
    const json env = json::object();
    json tree;
    tree["features"] = json::array({
        {{"id", "base"}, {"type", "box"}, {"name", "Block"}, {"length", 10.0},
         {"width", 4.0}, {"height", 3.0}, {"mode", "new"}},
        {{"id", "move"}, {"type", "transform"}, {"name", "Shift"}, {"body", "base"},
         {"translate", {20.0, 0.0, 0.0}}},
        {{"id", "pt"}, {"type", "point"}, {"name", "Datum"},
         {"method", "coordinate"}, {"x", 0}, {"y", 0}, {"z", 0}}});
    auto cache = make_compile_cache();
    const auto initial = compile_document(tree, env, cache.get(), quality);
    REQUIRE(initial.ok);
    auto center = [](const TopoDS_Shape& shape) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(shape, props);
        return props.CentreOfMass().X();
    };
    REQUIRE(initial.shapes.size() == 1);
    const double moved = center(initial.shapes.front());
    SUBCASE("from file") {
        json report;
        const auto bytes = compile_cache_encode(*cache, tree, env, quality, engine, "hash",
                                                std::size_t(1) << 30, report).str();
        cache = compile_cache_decode(bytes, tree, env, quality, engine, &initial.aicm, report);
        REQUIRE(cache);
        CHECK(report.at("checkpoints") == 3);
    }
    SUBCASE("in memory") {}
    auto& features = tree["features"];
    features[2]["name"] = "Block";
    const auto renamed = compile_document(tree, env, cache.get(), quality);
    REQUIRE(renamed.ok);
    CHECK(renamed.features_executed == 1);
    REQUIRE(renamed.tool_recs.size() == 1);
    CHECK(center(renamed.tool_recs.front().tool) == Approx(moved));
    CHECK(renamed.statuses.back().warning.find("duplicate feature name") != std::string::npos);
    features[1]["translate"][0] = 7.0;
    const auto earlier = compile_document(tree, env, cache.get(), quality);
    REQUIRE(earlier.ok);
    REQUIRE(earlier.tool_recs.size() == 1);
    CHECK(center(earlier.tool_recs.front().tool) == Approx(moved - 13.0));
    CHECK(center(renamed.tool_recs.front().tool) == Approx(moved));
}

TEST_CASE("persisted build state: over-budget checkpoints drop oldest first, then report") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    const json tree = doc_tree(id).at("tree");
    REQUIRE(doc_close(id));
    auto cache = make_compile_cache();
    const auto compiled = compile_document(tree, json::object(), cache.get());
    REQUIRE(compiled.ok);
    const auto quality = ::geom::DisplayQuality::Fine;
    json full_report;
    const std::string full = compile_cache_encode(*cache, tree, json::object(), quality,
                                                  stepplus_cache_engine_key(), "hash",
                                                  std::size_t(1) << 30, full_report).str();
    REQUIRE(!full.empty());
    CHECK(full_report.at("checkpoints_written") == 3);
    CHECK_FALSE(full_report.contains("reason"));

    json trimmed_report;
    const std::string trimmed = compile_cache_encode(*cache, tree, json::object(), quality,
                                                     stepplus_cache_engine_key(), "hash",
                                                     full.size() - 1, trimmed_report).str();
    INFO(trimmed_report.dump());
    REQUIRE(!trimmed.empty());
    CHECK(trimmed.size() < full.size());
    CHECK(trimmed_report.at("reason") == "budget");
    CHECK(trimmed_report.at("checkpoints_dropped").get<int>() > 0);
    // The deepest checkpoint survives: a decoded trimmed cache still restores the tail.
    json decoded;
    auto restored = compile_cache_decode(trimmed, tree, json::object(), quality,
                                         stepplus_cache_engine_key(), nullptr, decoded);
    REQUIRE(restored);
    CHECK(decoded.at("matched_features") == 3);

    json none_report;
    CHECK(compile_cache_encode(*cache, tree, json::object(), quality, stepplus_cache_engine_key(),
                               "hash", 16, none_report).empty());
    CHECK(none_report.at("written") == false);
    CHECK(none_report.at("reason") == "budget");
    CHECK(none_report.at("checkpoints_dropped") == 3);
}

TEST_CASE("persisted build state: an open that rebuilds a stale cache saves the build into its file") {
    using namespace chudware::doc;
    const std::string id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "stale.step+";
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    // An older engine epoch built this state: neither the display nor checkpoints serve.
    rewrite_container(path, [](StepPlusDoc& stored) {
        json header = json::parse(stored.extra.at("cache.json"));
        header["engine"] = "chudware-geomcache/0;occt=stale";
        stored.extra["cache.json"] = header.dump();
        stored.extra.erase("cache.ckpt");
        stored.extra["notes/readme.txt"] = "kept verbatim";
    });
    const auto authored = zip_members(path);

    const json before = compile_cache_stats();
    const json opened = doc_open(path.string());
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_miss_reason") == "engine_key");
    CHECK(executed_since(before) == 3);
    CHECK(opened.at("cache").at("writeback").at("reason") == "scheduled");
    drain_background_tasks();
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));

    // Only build state changed: the document, its metadata and every other member keep
    // their authored bytes.
    const auto rewritten = zip_members(path);
    for (const char* name : {"document.json", "meta.json", "thumbnail.png", "notes/readme.txt"})
        CHECK(rewritten.at(name) == authored.at(name));
    CHECK(rewritten.count("cache.ckpt") == 1);
    CHECK(json::parse(rewritten.at("cache.json")).at("engine") == stepplus_cache_engine_key());

    const json warm_before = compile_cache_stats();
    const json reopened = doc_open(path.string());
    INFO(reopened.at("cache").dump());
    CHECK(reopened.at("cache_hit") == true);
    CHECK(reopened.at("cache").at("hydrated_from") == "cache.ckpt");
    CHECK_FALSE(reopened.at("cache").contains("writeback"));
    CHECK(executed_since(warm_before) == 0);
    REQUIRE(doc_close(reopened.at("doc_id").get<std::string>()));
}

TEST_CASE("persisted build state: a write-back never replaces a file that changed after its read") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const std::string id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "guarded.step+";
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    const auto authored = zip_members(path);
    const std::string hash = stepplus_doc_hash(stepplus_open(path.string()).doc);
    const std::map<std::string, std::string> entries = {{"cache.json", "{}"}};
    const NativeFileStamp stamp = stepplus_file_stamp(path.string());
    REQUIRE(stamp.valid);

    // The build was for another tree (an edit that kept size and mtime).
    BuildStateWriteback refused =
        stepplus_write_build_state(path.string(), stamp, "another-document", entries);
    CHECK_FALSE(refused.written);
    CHECK(refused.reason == "document_changed");
    // A save landed after the read.
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    refused = stepplus_write_build_state(path.string(), stamp, hash, entries);
    CHECK_FALSE(refused.written);
    CHECK(refused.reason == "file_changed");

    CHECK(zip_members(path) == authored);
    for (const auto& entry : fs::directory_iterator(files.dir))
        CHECK(entry.path().filename() == path.filename());
}

TEST_CASE("persisted assembly cache: a rebuilt component saves its build and the assembly stays warm") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto part_path = files.dir / "leaf.step+";
    doc_save(part, part_path.string());
    REQUIRE(doc_close(part));
    const std::string assembly = doc_new("assembly", "WriteBackAssembly").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}},
    }), false);
    const auto path = files.dir / "assembly.step+";
    doc_save(assembly, path.string());
    REQUIRE(doc_close(assembly));
    // Both files carry state from an older engine epoch.
    auto stale = [](StepPlusDoc& stored) {
        json header = json::parse(stored.extra.at("cache.json"));
        header["engine"] = "chudware-geomcache/0;occt=stale";
        stored.extra["cache.json"] = header.dump();
        stored.extra.erase("cache.ckpt");
    };
    rewrite_container(part_path, stale);
    rewrite_container(path, stale);

    const json opened = doc_open(path.string());
    INFO(opened.at("cache").dump());
    CHECK(opened.at("cache_miss_reason") == "engine_key");
    const json& wb = opened.at("cache").at("writeback");
    CHECK(wb.at("reason") == "scheduled");
    REQUIRE(wb.at("components").size() == 1);
    CHECK(wb.at("components")[0].at("build_state").at("reason") == "scheduled");
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
    std::uint64_t active = 0, dirty = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!activity_counts(active, dirty) || active != 0) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // The component now opens warm on its own.
    const json leaf = doc_open(part_path.string());
    CHECK(leaf.at("cache_hit") == true);
    REQUIRE(doc_close(leaf.at("doc_id").get<std::string>()));
    // A rewrite of the component that keeps its document (here: only its mtime moves) does
    // not invalidate the assembly's saved display.
    fs::last_write_time(part_path, fs::last_write_time(part_path) + std::chrono::seconds(2));
    const json reopened = doc_open(path.string());
    INFO(reopened.at("cache").dump());
    CHECK(reopened.at("cache_hit") == true);
    REQUIRE(doc_close(reopened.at("doc_id").get<std::string>()));
}

#if defined(_WIN32)
TEST_CASE("a component opens while a build-state publication still holds the replaced file") {
    // A publication renames its stage over the archive, then syncs the directory and
    // closes the stage. Until that close its handle (write and delete access, read
    // sharing) is open on the archive, and an assembly loading the part reads it then.
    using namespace chudware::doc;
    const auto id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "published.step+";
    doc_save(id, path.string());
    const HANDLE publisher = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES,
                                         FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(publisher != INVALID_HANDLE_VALUE);
    StepPlusDoc component;
    CHECK_NOTHROW(component = stepplus_open_component(path.string()));
    CHECK(component.doc.contains("features"));
    CHECK_NOTHROW(stepplus_open(path.string()));
    CloseHandle(publisher);
}
#endif

TEST_CASE("a component cache refresh preserves an open part's next save but not external changes") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const auto id = make_box_doc();
    AppearanceFiles files(id);
    const auto path = files.dir / "open-component.step+";
    doc_save(id, path.string());
    const auto stamp = stepplus_file_stamp(path.string());
    const auto source = stepplus_open(path.string()).doc;
    REQUIRE(stamp.valid);
    // Reproduce the assembly worker winning the race against part verification.
    // A derived-only replacement must not mark an unsaved edit as saved.
    const json edit = {{"op", "edit_feature"}, {"id", source.at("features")[0].at("id")},
                       {"params", {{"length", 51.0}}}};
    const auto edited = doc_apply_ops(id, -1, json::array({edit}), false);
    REQUIRE(edited.at("volume").get<double>() == Approx(51.0 * 24.0 * 12.0));
    json state;
    const auto built = compile_component_with_build_state(path.string(), source, stamp, state);
    drain_background_tasks();
    REQUIRE(built.ok);
    REQUIRE(state.at("reason") == "scheduled");
    REQUIRE_FALSE(stepplus_file_stamp(path.string()) == stamp);
    CHECK(stepplus_open(path.string()).doc == source);
    bool dirty = false;
    const auto listed = doc_list();
    for (const auto& row : listed.at("docs"))
        if (row.at("doc_id") == id) dirty = row.at("dirty").get<bool>();
    CHECK(dirty);
    const auto saved = doc_save(id, path.string());
    INFO(saved.dump());
    CHECK_FALSE(saved.contains("code"));
    const auto stored = stepplus_open(path.string()).doc;
    const auto& length = stored.at("features")[0].at("params").at("length");
    CHECK((length.is_object() ? length.at("value") : length) == 51.0);

    // A cache update built from an externally changed file must not bless
    // that change, even when the authored feature history is identical.
    fs::last_write_time(path, fs::last_write_time(path) + std::chrono::seconds(2));
    const auto changed = stepplus_file_stamp(path.string());
    const auto rebuilt = compile_component_with_build_state(path.string(), stored, changed, state);
    drain_background_tasks();
    REQUIRE(rebuilt.ok);
    const auto outside = stepplus_file_stamp(path.string());
    REQUIRE_FALSE(outside == changed);
    CHECK(doc_save(id, path.string()).at("code") == "disk_changed");
    CHECK(stepplus_file_stamp(path.string()) == outside);
    CHECK(doc_close(id));
}

TEST_CASE("component build-state drain preserves history analysis across concurrent assembly builds") {
    using namespace chudware::doc;
    const auto suffix = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    AppearanceFiles files("component-history-" + suffix);
    drain_background_tasks();
    struct StateDirectory {
        bool had_previous = false;
        std::string previous;
        explicit StateDirectory(const std::filesystem::path& path) {
            if (const char* value = std::getenv("CHUDWARE_CELL_STATE")) {
                had_previous = true;
                previous = value;
            }
            if (chudware::test::setEnvironment("CHUDWARE_CELL_STATE", path.string().c_str()) != 0)
                throw std::runtime_error("cannot isolate component cache provenance");
        }
        ~StateDirectory() {
            chudware::test::setOrUnsetEnvironment(
                "CHUDWARE_CELL_STATE", had_previous ? previous.c_str() : nullptr);
        }
    } state(files.dir / "state");
    struct DrainTasks {
        ~DrainTasks() { drain_background_tasks(); }
    } drain;
    const json source{{"schema", "aicad.part/1"}, {"name", "Repeated cylinders"},
        {"features", json::array({
            {{"id", "first"}, {"type", "cylinder"},
             {"params", {{"radius", 5.0}, {"height", 30.0}, {"mode", "new"}}}},
            {{"id", "second"}, {"type", "cylinder"},
             {"params", {{"radius", 5.0}, {"height", 30.0}, {"mode", "new"},
                         {"at", {20.0, 0.0, 0.0}}}}}
        })}};
    const auto first = files.dir / "first.step+";
    const auto second = files.dir / "second.step+";
    stepplus_save(source, first.string(), {});
    stepplus_save(source, second.string(), {});
    const json assembly{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "left"}, {"fixed", true}, {"source", {{"path", first.string()}}}},
        {{"id", "right"}, {"fixed", true}, {"source", {{"path", second.string()}}}}
    })}};

    const AssemblyResult built = compile_assembly(assembly);
    REQUIRE(built.converged);
    REQUIRE(built.component_status.size() == 2);
    for (const auto& component : built.component_status) {
        REQUIRE(component.ok);
        REQUIRE(component.build_state.is_object());
        CHECK(component.build_state.at("reason") == "scheduled");
    }
    // The shutdown boundary must include the component's asynchronous
    // ops_response -> history_preview and the atomic file write.
    drain_background_tasks();
    for (const auto& path : {first, second}) {
        const auto saved = stepplus_open(path.string());
        CHECK(saved.doc == source);
        REQUIRE(saved.extra.count("cache.json") == 1);
        const json header = json::parse(saved.extra.at("cache.json"));
        CHECK(header.at("solved") == true);
        const json& history = header.at("response").at("model_history");
        CHECK(history.at("complete") == true);
        CHECK(history.at("metrics").at("feature_count") == 2);
        bool repeated_radius = false;
        for (const auto& finding : history.at("findings")) {
            if (finding.value("code", std::string()) == "repeated_dimension" &&
                finding.at("evidence").value("parameter", std::string()) == "radius")
                repeated_radius = true;
        }
        CHECK(repeated_radius);
    }
}

TEST_CASE("recovery snapshot reuses a warm assembly display without rebuilding") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto leaf_path = files.dir / "leaf.step+";
    doc_save(part, leaf_path.string());
    REQUIRE(doc_close(part));
    const std::string assembly = doc_new("assembly", "SnapshotAssembly").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", leaf_path.string()}}},
         {"fixed", true}},
    }), false);
    const auto source = files.dir / "assembly.step+";
    const auto recovery = files.dir / "recovery.step+";
    doc_save(assembly, source.string());
    REQUIRE(doc_close(assembly));

    const json opened = doc_open(source.string());
    REQUIRE(opened.at("cache_hit") == true);
    const std::string id = opened.at("doc_id");
    const json saved = doc_save(id, recovery.string(), true);
    CHECK(saved.at("revision") == opened.at("revision"));
    CHECK(saved.contains("metadata_revision"));
    CHECK(saved.at("cache").at("written") == true);
    CHECK_FALSE(session_dirty(id));
    const json restored = doc_open(recovery.string());
    CHECK(restored.at("cache_hit") == true);
    REQUIRE(doc_close(restored.at("doc_id").get<std::string>()));

    // A changed/missing source invalidates the captured display. Recovery keeps
    // the authored tree, rather than solving the assembly during the snapshot.
    const auto missing = files.dir / "leaf.missing";
    fs::rename(leaf_path, missing);
    const json stale = doc_save(id, recovery.string(), true);
    CHECK(stale.at("cache").at("skipped_reason") == "no_current_solve");
    CHECK_FALSE(stale.at("cache").at("written").get<bool>());
    CHECK_FALSE(fs::exists(leaf_path));
    fs::rename(missing, leaf_path);
    CHECK_FALSE(session_dirty(id));
    REQUIRE(doc_close(id));
}

TEST_CASE("filtered nested assembly rendering is stable across display activation") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "Roller").at("doc_id");
    AppearanceFiles files(part);
    const auto roller = files.dir / "roller.step+";
    doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "cylinder"},
            {"params", {{"radius", 40}, {"height", 12}}}}}},
    }), false);
    REQUIRE(doc_save(part, roller.string()).at("cache").at("written") == true);
    REQUIRE(doc_close(part));

    // The pair spans a larger box than either cylinder, so meshing it as one
    // compound changes the chord tolerance. The outer third roller is masked.
    auto pair = [&](const char* name, const std::filesystem::path& first, double x) {
        const std::string id = doc_new("assembly", name).at("doc_id");
        const json at = {1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        doc_apply_ops(id, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", first.string()}}}, {"fixed", true}},
            {{"op", "asm_insert_component"}, {"source", {{"path", roller.string()}}},
             {"fixed", true}, {"transform", at}},
        }), false);
        const auto path = files.dir / (std::string(name) + ".step+");
        REQUIRE(doc_save(id, path.string()).at("cache").at("written") == true);
        REQUIRE(doc_close(id));
        return path;
    };
    const auto child = pair("Rollers", roller, 150);
    const auto parent = pair("Conveyor", child, 450);
    const json opened = doc_open(parent.string(), false, true);
    REQUIRE(opened.at("cache_hit") == true);
    REQUIRE(opened.at("cache_trust") == "verified");
    REQUIRE(opened.at("cache_verification_pending") == false);
    const std::string id = opened.at("doc_id");
    const json view = {{"dir", {1, 1, 0.8}}, {"name", ""}, {"body_ids", {1}}, {"supersample", true}};
    const auto png = files.dir / "filtered.png";
    const auto cold = doc_render_view(id, png.string(), view, false);
    REQUIRE(cold.at("ok") == true);
    const auto pixels = file_bytes(png);
    REQUIRE(doc_activate(id).at("revision") == opened.at("revision"));
    const auto warm = doc_render_view(id, png.string(), view, false);
    REQUIRE(warm.at("ok") == true);
    CHECK(cold.at("frame") == warm.at("frame"));
    CHECK((pixels == file_bytes(png)));
    REQUIRE(doc_close(id));
}

// What a build that lost extruded spline walls saved: a face row without triangles and no
// `display_mesh`.
void save_like_a_build_with_holes(const std::filesystem::path& path) {
    rewrite_container(path, [](chudware::doc::StepPlusDoc& stored) {
        auto header = json::parse(stored.extra.at("cache.json"));
        REQUIRE(header.at("display_mesh") == 2);
        header.erase("display_mesh");
        stored.extra["cache.json"] = header.dump();
        std::string& mesh = stored.extra.at("cache.aicm");
        const auto face = mesh.find("FACE");
        REQUIRE(face != std::string::npos);
        // Chunk header, row count, then face_id and first_tri of the first row.
        mesh.replace(face + 12 + 4 + 8, 4, 4, '\0');
    });
}

TEST_CASE("a saved mesh with an empty face is rebuilt once, without running a feature") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto part_path = files.dir / "leaf.step+";
    doc_save(part, part_path.string());
    REQUIRE(doc_close(part));

    auto empty_faces = [](const json& opened) {
        render::DocMesh mesh;
        std::string error;
        REQUIRE(render::loadAicmFile(opened.at("tess").at("aicm_path"), mesh, error));
        long empty = 0, faces = 0;
        for (const auto& body : mesh.bodies)
            for (const auto& face : body.faces) { ++faces; empty += face.tri_count == 0; }
        CHECK(faces > 0);
        return empty;
    };
    auto heals = [&](const std::filesystem::path& path) {
        save_like_a_build_with_holes(path);
        const auto before = compile_cache_stats();
        const json healed = doc_open(path.string());
        CHECK(healed.at("cache_hit") == false);
        CHECK(healed.at("cache_miss_reason") == "mesh_incomplete");
        CHECK(empty_faces(healed) == 0);
        CHECK(executed_since(before) == 0);
        drain_background_tasks();
        REQUIRE(doc_close(healed.at("doc_id")));
        const json warm = doc_open(path.string());
        CHECK(warm.at("cache_hit") == true);
        CHECK(empty_faces(warm) == 0);
        REQUIRE(doc_close(warm.at("doc_id")));
    };
    SUBCASE("part") { heals(part_path); }
    SUBCASE("assembly that places the part twice") {
        const std::string assembly = doc_new("assembly", "Pair").at("doc_id");
        doc_apply_ops(assembly, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
             {"fixed", true}},
            {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
             {"fixed", true}},
        }), false);
        const auto path = files.dir / "pair.step+";
        doc_save(assembly, path.string());
        REQUIRE(doc_close(assembly));
        heals(path);
    }
}

TEST_CASE("persisted assembly cache: detached imports retain warm display and detect changes") {
    using namespace chudware::doc;
    const std::string part = make_box_doc();
    AppearanceFiles files(part);
    const auto part_path = files.dir / "leaf.step+";
    set_appearance(part, {{"color", {0.9, 0.05, 0.05}}});
    doc_save(part, part_path.string());
    const auto old_time = std::filesystem::last_write_time(part_path);
    const std::string assembly = doc_new("assembly", "DetachedCachedAssembly").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}},
         {"fixed", true}},
    }), false);
    const auto path = files.dir / "assembly.step+";
    doc_save(assembly, path.string());
    const auto stored = stepplus_open(path.string());
    REQUIRE(stored.doc["components"][0]["source"]["path"] == "leaf.step+");

    // Keep the original open: detaching must also give the imported copy a unique
    // display name, neither invalidating the saved display nor changing its source.
    const json opened = doc_open(path.string(), false, true);
    REQUIRE_MESSAGE(opened.value("cache_hit", false), opened.dump());
    CHECK(opened["tree"]["name"] != stored.doc["name"]);
    CHECK(opened["tree"]["components"][0]["source"]["path"] == part_path.string());
    CHECK(opened["tess"]["bodies"][0]["color"][0].get<float>() == Approx(0.9f));
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));

    SUBCASE("changed dependency still invalidates the display") {
        set_appearance(part, {{"color", {0.05, 0.05, 0.9}}});
        doc_save(part, part_path.string());
        std::filesystem::last_write_time(part_path, old_time + std::chrono::seconds(2));
        const json changed = doc_open(path.string(), false, true);
        CHECK_FALSE(changed.value("cache_hit", false));
        CHECK(changed["cache_miss_reason"] == "components_changed");
        CHECK(changed["tess"]["bodies"][0]["color"][2].get<float>() == Approx(0.9f));
        REQUIRE(doc_close(changed.at("doc_id").get<std::string>()));
    }
    SUBCASE("changed authored tree still invalidates the display") {
        rewrite_container(path, [](StepPlusDoc& document) {
            document.doc["components"][0]["transform"][3] = 12.0;
        });
        const json changed = doc_open(path.string(), false, true);
        CHECK_FALSE(changed.value("cache_hit", false));
        CHECK(changed["cache_miss_reason"] == "doc_hash");
        REQUIRE(doc_close(changed.at("doc_id").get<std::string>()));
    }
    REQUIRE(doc_close(assembly));
    REQUIRE(doc_close(part));
}

TEST_CASE("cache provenance: local saved parts reopen verified with zero executed features") {
    using namespace chudware::doc;
    const auto id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "authenticated.step+";
    doc_save(id, path.string());
    const auto saved = stepplus_open(path.string());
    REQUIRE(saved.extra.count("cache.provenance") == 1);
    CHECK(stepplus_cache_verified(saved.doc, saved.extra));
    REQUIRE(doc_close(id));
    const auto before = compile_cache_stats();
    const auto opened = doc_open(path.string());
    CHECK(opened.at("cache_trust") == "verified");
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(executed_since(before) == 0);
    CHECK(doc_activate(opened.at("doc_id")).at("rebuild").at("doc_status").at("features_executed") == 0);
    REQUIRE(doc_close(opened.at("doc_id")));
}

TEST_CASE("cache provenance: close can race a foreign part's verification") {
    using namespace chudware::doc;
    const auto source = make_box_doc();
    AppearanceFiles files(source);
    const auto path = files.dir / "foreign.step+";
    doc_save(source, path.string());
    REQUIRE(doc_close(source));
    auto members = zip_members(path);
    members.erase("cache.provenance");
    for (bool detached : {true, false}) {
        CAPTURE(detached);
        write_zip_members(path, members);
        const auto opened = doc_open(path.string(), false, detached);
        REQUIRE(opened.at("cache_verification_pending") == true);
        const std::string id = opened.at("doc_id");
        // Aim for the live result handoff, without requiring a particular
        // interleaving. A close must also succeed if verification wins.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        std::uint64_t active = 0, dirty = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (activity_counts(active, dirty) && !active) break;
            const auto list = doc_list();
            bool busy = false;
            for (const auto& entry : list.at("docs"))
                if (entry.at("doc_id") == id) busy = entry.value("busy", false);
            if (busy) break;
            std::this_thread::yield();
        }
        CHECK(doc_close(id));
        drain_background_tasks();
        CHECK_FALSE(doc_close(id));
    }
}

TEST_CASE("cache provenance: a foreign hybrid displays immediately then replaces and authenticates") {
    using namespace chudware::doc;
    const auto source = make_box_doc();
    const auto donor = make_box_doc();
    AppearanceFiles files(source);
    const auto target = files.dir / "hybrid.step+";
    const auto donor_path = files.dir / "donor.step+";
    const std::string feature = doc_tree(donor).at("tree").at("features").at(0).at("id");
    const auto donor_response = doc_apply_ops(donor, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 80.0}}}},
    }), false);
    doc_save(source, target.string());
    doc_save(donor, donor_path.string());
    REQUIRE(doc_close(source));
    REQUIRE(doc_close(donor));
    auto hybrid = zip_members(target);
    const auto foreign = zip_members(donor_path);
    hybrid["cache.aicm"] = foreign.at("cache.aicm");
    hybrid["cache.brep"] = foreign.at("cache.brep");
    hybrid.erase("cache.ckpt");
    json header = json::parse(foreign.at("cache.json"));
    header["doc_hash"] = stepplus_doc_hash(json::parse(hybrid.at("document.json")));
    hybrid["cache.json"] = header.dump();
    // Deliberately retain the original MAC: raw ZIP assembly must not re-sign the hybrid.
    mz_zip_archive archive{};
    REQUIRE(mz_zip_writer_init_file(&archive, target.string().c_str(), 0));
    for (const auto& [name, bytes] : hybrid)
        REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), bytes.data(), bytes.size(), MZ_NO_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&archive));
    mz_zip_writer_end(&archive);
    const auto imported = stepplus_open(target.string());
    CHECK_FALSE(stepplus_cache_verified(imported.doc, imported.extra));

    struct RefreshSinkGuard {
        std::shared_ptr<std::promise<void>> release = std::make_shared<std::promise<void>>();
        ~RefreshSinkGuard() {
            try { release->set_value(); } catch (...) {}
            set_cache_refresh_sink({});
        }
    } guard;
    auto promise = std::make_shared<std::promise<json>>();
    auto refreshed = promise->get_future();
    const auto release = guard.release->get_future().share();
    set_cache_refresh_sink([promise, release](const std::string&, const json& result) {
        promise->set_value(result);
        release.wait();  // publication itself remains lifecycle work
    });
    const json opened = doc_open(target.string());
    CHECK(opened.at("cache_hit") == true);
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("cache_verification_pending") == true);
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(opened.at("volume") == donor_response.at("volume"));
    REQUIRE(refreshed.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    const json replacement = refreshed.get();
    INFO(replacement.dump());
    std::uint64_t cache_active = 0, dirty = 0;
    const auto activity_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!activity_counts(cache_active, dirty)) {
        REQUIRE(std::chrono::steady_clock::now() < activity_deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(cache_active >= 1);
    guard.release->set_value();
    CHECK(replacement.at("cache_trust") == "verified");
    CHECK(replacement.at("mismatch") == true);
    CHECK(replacement.at("volume").get<double>() == Approx(40.0 * 24.0 * 12.0));
    REQUIRE(!replacement.at("warnings").empty());
    CHECK(replacement.at("cache_verification").at("writeback").at("written") == true);
    const auto rebuilt = stepplus_open(target.string());
    CHECK(stepplus_cache_verified(rebuilt.doc, rebuilt.extra));
    const std::string id = opened.at("doc_id");
    CHECK(doc_activate(id).at("volume") == replacement.at("volume"));
    REQUIRE(doc_close(id));
    const auto warm = doc_open(target.string());
    CHECK(warm.at("cache_trust") == "verified");
    CHECK(warm.at("cache").at("features_executed") == 0);
    REQUIRE(doc_close(warm.at("doc_id")));
}

TEST_CASE("cache provenance: immediate detached assembly activation verifies the original display") {
    using namespace chudware::doc;
    const auto part = make_box_doc();
    AppearanceFiles files(part);
    const auto leaf = files.dir / "leaf.step+";
    const auto path = files.dir / "assembly.step+";
    doc_save(part, leaf.string());
    REQUIRE(doc_close(part));
    auto save_at = [&](double x) {
        const std::string id = doc_new("assembly", "Placement").at("doc_id");
        const json at = {1, 0, 0, x, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        doc_apply_ops(id, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", leaf.string()}}},
             {"fixed", true}, {"transform", at}},
        }), false);
        REQUIRE(doc_save(id, path.string()).at("cache").at("written") == true);
        REQUIRE(doc_close(id));
        return zip_members(path);
    };
    const auto displaced = save_at(25.0);
    auto original = save_at(0.0);
    REQUIRE(original.at("cache.aicm") != displaced.at("cache.aicm"));
    REQUIRE(stepplus_open(path.string()).doc.at("components").at(0).at("source").at("path")
            == "leaf.step+");
    auto component = zip_members(leaf);
    component.erase("cache.provenance");
    write_zip_members(leaf, component);
    original.erase("cache.provenance");
    for (const bool stale : {false, true}) {
        CAPTURE(stale);
        auto members = original;
        if (stale) members["cache.aicm"] = displaced.at("cache.aicm");
        write_zip_members(path, members);
        const json opened = doc_open(path.string(), false, true);
        const std::string id = opened.at("doc_id");
        // The first read must not mistake rebased relative sources for an edit
        // and restart verification against an already replaced display.
        const json first = doc_activate(id);
        drain_background_tasks();
        const json result = doc_activate(id);
        REQUIRE(opened.at("cache_hit") == true);
        CHECK(opened.at("cache_verification_pending") == true);
        CHECK(first.at("revision") == opened.at("revision"));
        CHECK(result.at("revision") == opened.at("revision"));
        CHECK_FALSE(session_dirty(id));
        CHECK(result.at("cache_trust") == "verified");
        CHECK(result.at("cache_verification").at("completed") == true);
        CHECK(result.at("cache_verification").at("mismatch") == stale);
        REQUIRE(doc_close(id));
        CHECK(zip_members(path) == members);
    }
}

TEST_CASE("cache provenance: foreign assembly display stays warm until its background refresh") {
    using namespace chudware::doc;
    const auto part = make_box_doc();
    AppearanceFiles files(part);
    const auto leaf = files.dir / "leaf.step+";
    doc_save(part, leaf.string());
    REQUIRE(doc_close(part));
    const auto component = stepplus_open_component(leaf.string());
    CHECK(component.extra.count("cache.aicm") == 0);
    CHECK(component.extra.count("cache.ckpt") == 0);
    CHECK(stepplus_cache_verified(component.doc, component.extra, true));
    auto changed_member = component.extra;
    changed_member["cache.brep"].back() ^= 1;
    CHECK_FALSE(stepplus_cache_verified(component.doc, changed_member, true));
    const std::string assembly = doc_new("assembly", "AuthenticatedAssembly").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", leaf.string()}}}, {"fixed", true}},
    }), false);
    const auto path = files.dir / "assembly.step+";
    doc_save(assembly, path.string());
    REQUIRE(doc_close(assembly));
    auto members = zip_members(path);
    members.erase("cache.provenance");
    mz_zip_archive archive{};
    REQUIRE(mz_zip_writer_init_file(&archive, path.string().c_str(), 0));
    for (const auto& [name, bytes] : members)
        REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), bytes.data(), bytes.size(),
                                     MZ_NO_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&archive));
    mz_zip_writer_end(&archive);
    struct RefreshSinkGuard { ~RefreshSinkGuard() { set_cache_refresh_sink({}); } } guard;
    auto promise = std::make_shared<std::promise<json>>();
    auto refreshed = promise->get_future();
    set_cache_refresh_sink([promise](const std::string&, const json& result) {
        promise->set_value(result);
    });
    const auto before = compile_cache_stats();
    const auto opened = doc_open(path.string());
    CHECK(opened.at("cache_hit") == true);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache_trust") == "unverified");
    REQUIRE(opened.at("tess").at("bodies").size() == 1);
    REQUIRE(refreshed.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    const auto replacement = refreshed.get();
    INFO(replacement.dump());
    CHECK(replacement.at("cache_trust") == "verified");
    CHECK(replacement.at("cache_verification").at("completed") == true);
    CHECK(replacement.at("cache_verification").at("writeback").at("written") == true);
    CHECK(executed_since(before) == 0);
    const auto authenticated = stepplus_open(path.string());
    CHECK(stepplus_cache_verified(authenticated.doc, authenticated.extra));
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
    const auto warm = doc_open(path.string());
    CHECK(warm.at("cache_trust") == "verified");
    CHECK(warm.at("cache_hit") == true);
    REQUIRE(doc_close(warm.at("doc_id").get<std::string>()));
}

TEST_CASE("cache provenance: an assembly that can save no build state is verified once") {
    using namespace chudware::doc;
    const std::string source = make_box_doc();
    const std::string donor = make_box_doc();
    AppearanceFiles files(source);
    const auto leaf = files.dir / "once_leaf.step+";
    const auto donor_path = files.dir / "once_donor.step+";
    const std::string feature = doc_tree(donor).at("tree").at("features").at(0).at("id");
    doc_apply_ops(donor, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 80.0}}}}
    }), false);
    doc_save(source, leaf.string());
    doc_save(donor, donor_path.string());
    REQUIRE(doc_close(source));
    REQUIRE(doc_close(donor));
    // A usable BREP with no trusted signature, as a part saved on another machine has.
    auto members = zip_members(leaf);
    members["cache.brep"] = zip_members(donor_path).at("cache.brep");
    members.erase("cache.provenance");
    mz_zip_archive archive{};
    REQUIRE(mz_zip_writer_init_file(&archive, leaf.string().c_str(), 0));
    for (const auto& [name, bytes] : members)
        REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), bytes.data(), bytes.size(),
                                     MZ_NO_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&archive));
    mz_zip_writer_end(&archive);

    // The second component never loads, so the assembly has no build state to save.
    const json identity = {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
                           0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0};
    const json assembly{{"schema", "aicad.asm/1"}, {"mates", json::array()},
        {"components", json::array({
            {{"id", "leaf"}, {"fixed", true}, {"transform", identity},
             {"source", {{"path", leaf.string()}}}},
            {{"id", "absent"}, {"fixed", true}, {"transform", identity},
             {"source", {{"path", (files.dir / "once_absent.step+").string()}}}}})}};
    const auto outer = files.dir / "once_outer.step+";
    stepplus_save(assembly, outer.string(), {});

    struct RefreshSinkGuard { ~RefreshSinkGuard() { set_cache_refresh_sink({}); } } guard;
    auto verifications = std::make_shared<std::atomic<int>>(0);
    auto last = std::make_shared<json>();
    auto last_mutex = std::make_shared<std::mutex>();
    set_cache_refresh_sink([=](const std::string&, const json& result) {
        std::lock_guard<std::mutex> lock(*last_mutex);
        *last = result;
        verifications->fetch_add(1);
    });
    const json opened = doc_open(outer.string());
    const std::string id = opened.at("doc_id");
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("cache_verification_pending") == true);
    std::uint64_t active = 0, dirty = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (verifications->load() == 0 || !activity_counts(active, dirty) || active != 0) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // It used to stay "unverified" and verify again after every response, without end.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    REQUIRE(activity_counts(active, dirty));
    CHECK(active == 0);
    CHECK(verifications->load() == 1);
    {
        std::lock_guard<std::mutex> lock(*last_mutex);
        INFO(last->dump());
        CHECK(last->at("cache_trust") == "verified");
        CHECK(last->at("cache_verification").at("completed") == true);
    }
    REQUIRE(doc_close(id));
}

TEST_CASE("cache provenance: nested foreign component bodies require assembly verification") {
    using namespace chudware::doc;
    const std::string source = make_box_doc();
    const std::string donor = make_box_doc();
    AppearanceFiles files(source);
    const auto leaf = files.dir / "foreign_leaf.step+";
    const auto donor_path = files.dir / "foreign_donor.step+";
    const std::string feature = doc_tree(donor).at("tree").at("features").at(0).at("id");
    doc_apply_ops(donor, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 80.0}}}}
    }), false);
    doc_save(source, leaf.string());
    doc_save(donor, donor_path.string());
    REQUIRE(doc_close(source));
    REQUIRE(doc_close(donor));

    // The leaf claims the original authored history, but contains a usable BREP
    // from a different part and has no trusted signature.
    auto members = zip_members(leaf);
    members["cache.brep"] = zip_members(donor_path).at("cache.brep");
    members.erase("cache.provenance");
    mz_zip_archive archive{};
    REQUIRE(mz_zip_writer_init_file(&archive, leaf.string().c_str(), 0));
    for (const auto& [name, bytes] : members)
        REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), bytes.data(), bytes.size(),
                                     MZ_NO_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&archive));
    mz_zip_writer_end(&archive);
    const auto foreign = stepplus_open_component(leaf.string());
    REQUIRE_FALSE(stepplus_cache_verified(foreign.doc, foreign.extra, true));

    // Two nested assembly files put the foreign body several levels below the
    // top-level session and exercise recursive propagation of its trust.
    auto make_assembly = [](const std::filesystem::path& source_path) {
        return json{{"schema", "aicad.asm/1"}, {"components", json::array({
            {{"id", "component"}, {"fixed", true},
             {"source", {{"path", source_path.string()}}},
             {"transform", {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
                            0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0}}}
        })}, {"mates", json::array()}};
    };
    const auto inner = files.dir / "inner.step+";
    const auto middle = files.dir / "middle.step+";
    const auto outer = files.dir / "outer.step+";
    stepplus_save(make_assembly(leaf), inner.string(), {});
    stepplus_save(make_assembly(inner), middle.string(), {});
    // Two components force the top-level parallel prefetch path, including
    // during background verification of nested descendants.
    json outer_doc = make_assembly(middle);
    outer_doc["components"].push_back({
        {"id", "second"}, {"fixed", true}, {"source", {{"path", middle.string()}}},
        {"transform", {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
                       0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0}}
    });
    stepplus_save(outer_doc, outer.string(), {});

    struct RefreshSinkGuard { ~RefreshSinkGuard() { set_cache_refresh_sink({}); } } guard;
    auto promise = std::make_shared<std::promise<json>>();
    auto refreshed = promise->get_future();
    set_cache_refresh_sink([promise](const std::string&, const json& result) {
        promise->set_value(result);
    });
    const json opened = doc_open(outer.string());
    const std::string id = opened.at("doc_id");
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("cache_verification_pending") == true);
    REQUIRE(opened.at("tess").at("bodies").size() == 2);
    REQUIRE(refreshed.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    const json replacement = refreshed.get();
    INFO(replacement.dump());
    CHECK(replacement.at("mismatch") == true);
    CHECK(replacement.at("cache_trust") == "verified");
    CHECK(replacement.at("cache_verification").at("completed") == true);
    CHECK(replacement.at("cache_verification").at("writeback").at("written") == true);
    const json bbox = doc_bbox(id);
    CHECK(bbox.at("max")[0].get<double>() - bbox.at("min")[0].get<double>() == Approx(40.0));
    const auto authenticated = stepplus_open(outer.string());
    REQUIRE(stepplus_cache_verified(authenticated.doc, authenticated.extra));
    REQUIRE(authenticated.extra.count("cache.aicm") == 1);
    const auto& cache_mesh = authenticated.extra.at("cache.aicm");
    render::DocMesh mesh;
    std::string mesh_error;
    REQUIRE_MESSAGE(render::loadAicmBytes(
        reinterpret_cast<const uint8_t*>(cache_mesh.data()), cache_mesh.size(), mesh, mesh_error),
        mesh_error);
    REQUIRE(mesh.bodies.size() == 2);
    const auto& pos = mesh.bodies[0].pos;
    REQUIRE(pos.size() >= 3);
    float min_x = pos[0], max_x = pos[0];
    for (size_t i = 3; i < pos.size(); i += 3) {
        min_x = std::min(min_x, pos[i]);
        max_x = std::max(max_x, pos[i]);
    }
    CHECK(max_x - min_x == Approx(40.0));
    REQUIRE(doc_close(id));
    const json reopened = doc_open(outer.string());
    CHECK(reopened.at("cache_hit") == true);
    CHECK(reopened.at("cache_trust") == "verified");
    const std::string reopened_id = reopened.at("doc_id");
    const json reopened_bbox = doc_bbox(reopened_id);
    CHECK(reopened_bbox.at("max")[0].get<double>() - reopened_bbox.at("min")[0].get<double>() ==
          Approx(40.0));
    REQUIRE(doc_close(reopened_id));
    // Hydrating another nested assembly must not resurrect the foreign body
    // from the process-wide component cache after its leaf has been rebuilt.
    const json reopened_inner = doc_open(inner.string());
    CHECK(reopened_inner.at("cache_trust") == "verified");
    CHECK(reopened_inner.at("cache_verification_pending") == false);
    const std::string inner_id = reopened_inner.at("doc_id");
    const json inner_bbox = doc_bbox(inner_id);
    CHECK(inner_bbox.at("max")[0].get<double>() - inner_bbox.at("min")[0].get<double>() ==
          Approx(40.0));
    REQUIRE(doc_close(inner_id));

    const auto rebuilt_leaf = stepplus_open_component(leaf.string());
    CHECK(stepplus_cache_verified(rebuilt_leaf.doc, rebuilt_leaf.extra, true));
    const json reopened_leaf = doc_open(leaf.string());
    CHECK(reopened_leaf.at("cache_hit") == true);
    CHECK(reopened_leaf.at("cache_trust") == "verified");
    const std::string leaf_id = reopened_leaf.at("doc_id");
    const json leaf_bbox = doc_bbox(leaf_id);
    CHECK(leaf_bbox.at("max")[0].get<double>() - leaf_bbox.at("min")[0].get<double>() ==
          Approx(40.0));
    REQUIRE(doc_close(leaf_id));
}

TEST_CASE("cache provenance: unverified component loads do not recertify older cached bodies") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const std::string source = make_box_doc();
    const std::string donor = make_box_doc();
    AppearanceFiles files(source);
    const auto leaf = files.dir / "leaf.step+";
    const auto donor_path = files.dir / "donor.step+";
    const std::string feature = doc_tree(donor).at("tree").at("features").at(0).at("id");
    doc_apply_ops(donor, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 80.0}}}}
    }), false);
    doc_save(source, leaf.string());
    doc_save(donor, donor_path.string());
    REQUIRE(doc_close(source));
    REQUIRE(doc_close(donor));

    auto assembly_for = [](const fs::path& path) {
        return json{{"schema", "aicad.asm/1"}, {"components", json::array({
            {{"id", "component"}, {"fixed", true}, {"source", {{"path", path.string()}}},
             {"transform", {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
                            0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0}}}
        })}, {"mates", json::array()}};
    };
    json assembly = assembly_for(leaf);
    SUBCASE("direct component") {}
    SUBCASE("nested component") {
        const auto inner = files.dir / "inner.step+";
        stepplus_save(assembly, inner.string(), {});
        assembly = assembly_for(inner);
    }
    auto volume = [](const AssemblyResult& result) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(result.bodies.at(0).shape_local, props);
        return props.Mass();
    };
    const auto trusted = compile_assembly(assembly);
    REQUIRE(trusted.bodies.size() == 1);
    REQUIRE(trusted.component_status.size() == 1);
    REQUIRE(trusted.component_status[0].ok);
    CHECK(volume(trusted) == Approx(40.0 * 24.0 * 12.0));

    auto members = zip_members(leaf);
    members["cache.brep"] = zip_members(donor_path).at("cache.brep");
    members.erase("cache.provenance");
    const auto old_time = fs::last_write_time(leaf);
    write_zip_members(leaf, members);
    fs::last_write_time(leaf, old_time + std::chrono::seconds(2));

    // No session verification runs here: both loads must disclose the foreign
    // body, not reuse the old trusted body after the first load notes its stamp.
    for (int i = 0; i < 2; ++i) {
        const auto unverified = compile_assembly(assembly);
        REQUIRE(unverified.bodies.size() == 1);
        REQUIRE(unverified.component_status.size() == 1);
        REQUIRE(unverified.component_status[0].ok);
        CHECK(unverified.component_status[0].build_state.value("cache_trust", std::string()) ==
              "unverified");
        CHECK(volume(unverified) == Approx(80.0 * 24.0 * 12.0));
    }
}

// A part whose saved build state fails verification (another machine's signature, an
// older engine) is loaded once per file version, not on every assembly rebuild: each
// reload had new topology, so every edit of the assembly also re-meshed it.
TEST_CASE("cache provenance: an unverified component is loaded once per file version") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    const std::string source = make_box_doc();
    const std::string donor = make_box_doc();
    AppearanceFiles files(source);
    const auto leaf = files.dir / "leaf.step+";
    const auto donor_path = files.dir / "donor.step+";
    const std::string feature = doc_tree(donor).at("tree").at("features").at(0).at("id");
    doc_apply_ops(donor, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 80.0}}}}
    }), false);
    doc_save(source, leaf.string());
    doc_save(donor, donor_path.string());
    REQUIRE(doc_close(source));
    REQUIRE(doc_close(donor));

    const json assembly = {{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "component"}, {"fixed", true}, {"source", {{"path", leaf.string()}}},
         {"transform", {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0,
                        0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0}}}
    })}, {"mates", json::array()}};
    auto volume = [](const AssemblyResult& result) {
        GProp_GProps props;
        BRepGProp::VolumeProperties(result.bodies.at(0).shape_local, props);
        return props.Mass();
    };
    auto trust = [](const AssemblyResult& result) {
        return result.component_status.at(0).build_state.value("cache_trust", std::string());
    };
    REQUIRE(compile_assembly(assembly).bodies.size() == 1);

    const auto trusted_members = zip_members(leaf);
    auto members = trusted_members;
    members["cache.brep"] = zip_members(donor_path).at("cache.brep");
    members.erase("cache.provenance");
    const auto old_time = fs::last_write_time(leaf);
    write_zip_members(leaf, members);
    fs::last_write_time(leaf, old_time + std::chrono::seconds(2));

    const auto first = compile_assembly(assembly);
    const auto second = compile_assembly(assembly);
    REQUIRE(first.bodies.size() == 1);
    REQUIRE(second.bodies.size() == 1);
    CHECK(trust(first) == "unverified");
    CHECK(trust(second) == "unverified");
    CHECK(volume(second) == Approx(80.0 * 24.0 * 12.0));
    CHECK(second.bodies[0].shape_local.TShape() == first.bodies[0].shape_local.TShape());

    // The repairing write-back is a new file version: its body replaces the kept one.
    write_zip_members(leaf, trusted_members);
    fs::last_write_time(leaf, old_time + std::chrono::seconds(4));
    const auto repaired = compile_assembly(assembly);
    REQUIRE(repaired.bodies.size() == 1);
    CHECK(trust(repaired) != "unverified");
    CHECK(volume(repaired) == Approx(40.0 * 24.0 * 12.0));
    CHECK(repaired.bodies[0].shape_local.TShape() != second.bodies[0].shape_local.TShape());
}

TEST_CASE("foreign admitted checkpoints reopen warm when an unrelated display header is skipped") {
    using namespace chudware::doc;
    const auto id = make_three_box_part();
    AppearanceFiles files(id);
    const auto path = files.dir / "foreign-checkpoints.step+";
    doc_save(id, path.string());
    REQUIRE(doc_close(id));
    auto members = zip_members(path);
    auto header = json::parse(members.at("cache.json"));
    header["padding"] = std::string(8u * 1024u * 1024u, ' ');
    members["cache.json"] = header.dump();
    members.erase("cache.provenance");
    mz_zip_archive archive{};
    REQUIRE(mz_zip_writer_init_file(&archive, path.string().c_str(), 0));
    for (const auto& [name, bytes] : members)
        REQUIRE(mz_zip_writer_add_mem(&archive, name.c_str(), bytes.data(), bytes.size(),
            name == "cache.json" ? MZ_BEST_COMPRESSION : MZ_NO_COMPRESSION));
    REQUIRE(mz_zip_writer_finalize_archive(&archive));
    mz_zip_writer_end(&archive);
    const auto loaded = stepplus_open(path.string());
    REQUIRE(loaded.skipped.at("cache.json") == "compression_ratio");
    CHECK_FALSE(stepplus_cache_verified(loaded.doc, loaded.extra));
    struct RefreshSinkGuard { ~RefreshSinkGuard() { set_cache_refresh_sink({}); } } guard;
    auto promise = std::make_shared<std::promise<json>>();
    auto refreshed = promise->get_future();
    set_cache_refresh_sink([promise](const std::string&, const json& result) {
        promise->set_value(result);
    });
    const auto opened = doc_open(path.string());
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("warm") == true);
    CHECK(opened.at("cache_trust") == "unverified");
    CHECK(opened.at("cache_verification_pending") == true);
    CHECK(opened.at("cache").at("features_executed") == 0);
    CHECK(opened.at("volume").get<double>() == Approx(kThreeBoxVolume));
    REQUIRE(refreshed.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    const auto replacement = refreshed.get();
    CHECK(replacement.at("cache_trust") == "verified");
    CHECK(replacement.at("cache_verification").at("writeback").at("written") == true);
    REQUIRE(doc_close(opened.at("doc_id").get<std::string>()));
}

TEST_CASE("native activity counts dirty documents until successful save or close") {
    using namespace chudware::doc;
    std::uint64_t cache = 0, before = 0, dirty = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!activity_counts(cache, before) || cache != 0) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto id = make_box_doc();
    AppearanceFiles files(id);
    REQUIRE(activity_counts(cache, dirty));
    CHECK(dirty == before + 1);
    doc_save(id, (files.dir / "activity.step+").string());
    REQUIRE(activity_counts(cache, dirty));
    CHECK(dirty == before);
    doc_set_name(id, "changed");
    REQUIRE(activity_counts(cache, dirty));
    CHECK(dirty == before + 1);
    REQUIRE(doc_close(id));
    REQUIRE(activity_counts(cache, dirty));
    CHECK(dirty == before);
}

TEST_CASE("drawing activity clears only for its successfully saved exact revision") {
    using namespace chudware::doc;
    std::uint64_t before = 0, dirty = 0;
    REQUIRE(dirty_drawing_count(before));
    const auto source = make_box_doc();
    AppearanceFiles files(source);
    const auto drawing = drawing_new(json::object(), json::object(), "ActivityDrawing", source)
                             .at("doc_id").get<std::string>();
    REQUIRE(dirty_drawing_count(dirty));
    CHECK(dirty == before + 1);
    const auto path = (files.dir / "drawing-activity.step+").string();
    doc_save(source, path);
    dirty = 0; REQUIRE(dirty_drawing_count(dirty)); CHECK(dirty == before);
    drawing_set_units(drawing, "IPS");
    doc_save(source, (files.dir / "snapshot.step+").string(), true);
    dirty = 0; REQUIRE(dirty_drawing_count(dirty)); CHECK(dirty == before + 1);
    DrawingSaveRevisions captured;
    drawings_for_source(source, captured);
    drawing_set_units(drawing, "MMGS");  // races an earlier save snapshot
    drawings_saved(captured);
    dirty = 0; REQUIRE(dirty_drawing_count(dirty)); CHECK(dirty == before + 1);
    doc_save(source, path);
    dirty = 0; REQUIRE(dirty_drawing_count(dirty)); CHECK(dirty == before);
    REQUIRE(drawing_close(drawing));
    REQUIRE(doc_close(source));
}

// ---- material-derived default appearance (doc_ops §40) ---------------------------------------

namespace {
void check_look(const float color[3], float metallic, float roughness, const json& look) {
    REQUIRE(look.is_object());
    for (int k = 0; k < 3; ++k) CHECK(color[k] == Approx(look["color"][k].get<double>()));
    CHECK(metallic == Approx(look["metallic"].get<double>()));
    CHECK(roughness == Approx(look["roughness"].get<double>()));
}
void check_body_look(const aicm::AicmBody& body, const json& look) {
    check_look(body.color, body.metallic, body.roughness, look);
}
double luminance(const json& look) {
    return 0.2126 * look["color"][0].get<double>() + 0.7152 * look["color"][1].get<double>() +
           0.0722 * look["color"][2].get<double>();
}
}  // namespace

TEST_CASE("material appearance: every registry material resolves a sensible default look") {
    namespace mat = chudware::materials;
    REQUIRE(mat::available());
    // Every row has a look; none falls back to the neutral default.
    const json all = mat::all_materials();
    REQUIRE(all.size() > 50);
    for (auto it = all.begin(); it != all.end(); ++it) {
        INFO("material " << it.key());
        const json look = mat::appearance(it.key());
        REQUIRE(look.is_object());
        REQUIRE(look["color"].size() == 3);
        CHECK(look["metallic"].get<double>() >= 0.0);
        CHECK(look["roughness"].get<double>() <= 1.0);
    }
    auto family = [&](const char* name) {
        INFO("name " << name);
        const json look = mat::appearance(name);
        REQUIRE(look.is_object());
        return look;
    };
    auto metal = [](const json& l) { return l["metallic"].get<double>(); };
    auto rgb = [](const json& l, int k) { return l["color"][k].get<double>(); };
    // Metals: aluminium bright, steel darker, stainless between, brass/copper warm, all metallic.
    const json al = family("6061-T6"), st = family("A36"), ss = family("304"),
               brass = family("C360"), cu = family("C110"), ti = family("Ti-6Al-4V");
    for (const json& l : {al, st, ss, brass, cu, ti}) CHECK(metal(l) >= 0.8);
    CHECK(luminance(al) > luminance(ss));
    CHECK(luminance(ss) > luminance(st));
    CHECK(rgb(brass, 0) > rgb(brass, 2) + 0.3);  // gold
    CHECK(rgb(cu, 0) > rgb(cu, 1));              // copper red-orange
    CHECK(ti["family"] == "titanium");
    // FR-4 green, carbon fibre near-black satin, LiPo pouch dark, rubber black matte.
    const json fr4 = family("FR-4"), cf = family("carbon fiber plate"), lipo = family("LiPo"),
               rubber = family("natural rubber");
    CHECK(rgb(fr4, 1) > rgb(fr4, 0) + 0.2);
    CHECK(luminance(cf) < 0.1);
    CHECK(cf["roughness"].get<double>() < 0.5);
    CHECK(luminance(family("carbon_fiber_ud")) < 0.1);
    CHECK(luminance(lipo) < 0.2);
    CHECK(luminance(rubber) < 0.2);
    CHECK(rubber["roughness"].get<double>() >= 0.8);
    // Plastics are dielectric and plausible: nylon off-white, PLA light, ABS dark, TPU black.
    for (const char* p : {"PLA", "PETG", "ABS", "ASA", "TPU", "nylon", "PEEK", "HDPE"})
        CHECK(metal(family(p)) == Approx(0.0));
    CHECK(luminance(family("nylon")) > 0.8);
    CHECK(luminance(family("PLA")) > 0.8);
    CHECK(luminance(family("ABS")) < 0.3);
    CHECK(luminance(family("TPU")) < 0.2);
    CHECK(family("PETG")["family"] == "petg");
    // Glass and clear polymers glossy and pale; wood tan.
    CHECK(family("glass_soda_lime")["family"] == "glass");
    CHECK(family("glass_soda_lime")["roughness"].get<double>() < 0.1);
    CHECK(family("polycarbonate")["family"] == "clear_polymer");
    CHECK(rgb(family("finnish_birch_plywood_9mm_7ply"), 0) > 0.6);
    // A custom material's label names its family; an unknown label keeps the default look.
    CHECK(mat::appearance("custom:carbon fibre plate;rho=1.6")["family"] == "carbon_fiber");
    CHECK(mat::appearance("custom:Mystery widget;rho=1.2").is_null());
    CHECK(mat::appearance("no such material").is_null());
    // Subject before ingredient: carbon STEEL is steel, stainless steel is stainless.
    CHECK(family("steel_1045")["family"] == "steel");
    CHECK(mat::appearance("custom:carbon steel bracket;rho=7.85")["family"] == "steel");
    CHECK(mat::appearance("custom:stainless steel shim;rho=7.9")["family"] == "stainless");
}

TEST_CASE("material appearance: set_material bakes its look; explicit appearance wins; placeholder stays neutral") {
    using namespace chudware::doc;
    const std::string id = make_box_doc();
    // A new part carries only the template placeholder: neutral default look.
    {
        const auto bodies = doc_tessellate_bodies(id);
        REQUIRE(bodies.size() == 1);
        CHECK(bodies[0].color[0] == Approx(0.62f));
    }
    // The live demo case: a carbon fibre plate rendered steel-blue. Its material now paints it.
    json resp = doc_apply_ops(id, -1, json::array({{{"op", "set_material"},
                                                     {"key", "carbon fiber plate"}}}), false);
    const json cf = chudware::materials::appearance("carbon fiber plate");
    {
        const json& b = resp.at("tess").at("bodies").at(0);  // host body list / viewport
        float c[3] = {b["color"][0].get<float>(), b["color"][1].get<float>(),
                      b["color"][2].get<float>()};
        check_look(c, b["metallic"].get<float>(), b["roughness"].get<float>(), cf);
        const auto bodies = doc_tessellate_bodies(id);  // render_part path
        REQUIRE(bodies.size() == 1);
        check_body_look(bodies[0], cf);
        CHECK_FALSE(resp.at("tree").contains("appearances"));  // derived, not stored
    }
    // A custom material whose label names a family looks like it too.
    doc_apply_ops(id, -1, json::array({{{"op", "set_material"},
                                        {"key", "custom:FR4 pcb stand-in;rho=1.85"}}}), false);
    check_body_look(doc_tessellate_bodies(id).at(0), chudware::materials::appearance("FR-4"));
    // An explicit appearance beats the material and survives a later material change.
    set_appearance(id, json{{"color", json::array({0.9, 0.1, 0.1})}});
    doc_apply_ops(id, -1, json::array({{{"op", "set_material"}, {"key", "brass_c360"}}}), false);
    {
        const auto bodies = doc_tessellate_bodies(id);
        CHECK(bodies[0].color[0] == Approx(0.9f));
        CHECK(bodies[0].color[1] == Approx(0.1f));
    }
    // Clearing it returns the body to its material's look.
    set_appearance(id, json{{"color", nullptr}});
    check_body_look(doc_tessellate_bodies(id).at(0), chudware::materials::appearance("C360"));
    // A per-body override paints only that body.
    doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Second"}, {"params", {
            {"length", 10}, {"width", 10}, {"height", 10}, {"at", {60, 0, 0}}, {"mode", "new"}}}}}},
        {{"op", "set_material"}, {"key", "FR-4"}, {"id", "b2"}},
    }), false);
    const auto two = doc_tessellate_bodies(id);
    REQUIRE(two.size() == 2);
    check_body_look(two[0], chudware::materials::appearance("C360"));
    check_body_look(two[1], chudware::materials::appearance("FR-4"));
    // The saved file reopens with the same looks.
    AppearanceFiles files(id);
    const auto path = files.dir / "materials.step+";
    doc_save(id, path.string());
    const std::string reopened = doc_open(path.string()).at("doc_id");
    const auto again = doc_tessellate_bodies(reopened);
    REQUIRE(again.size() == 2);
    check_body_look(again[1], chudware::materials::appearance("FR-4"));
}

TEST_CASE("assembly material: a component material weighs and paints a plain STEP stand-in") {
    using namespace chudware::doc;
    // Live demo: a LiPo modelled as a STEP stand-in carried no material, so the drone rollup
    // weighed it as 7.85 g/cm^3 steel, and set_material on the assembly answered ok but changed
    // nothing. Now: the stand-in is unweighed until it has a material, the assembly refuses a
    // material of its own, and a component material resolves the registry density and look.
    const std::string part = make_box_doc();  // 40 x 24 x 12 mm = 11.52 cm^3
    AppearanceFiles files(part);
    const auto step = files.dir / "lipo.step";
    doc_export_step(part, step.string());
    doc_apply_ops(part, -1, json::array({{{"op", "set_material"}, {"key", "FR-4"}}}), false);
    const auto pcb = files.dir / "pcb.step+";
    doc_save(part, pcb.string());
    const std::string asmid = doc_new("assembly", "Drone").at("doc_id");
    doc_apply_ops(asmid, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", pcb.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", step.string()}}}, {"fixed", true},
         {"transform", {1, 0, 0, 50, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}}},
    }), false);
    const double v_cm3 = 40.0 * 24.0 * 12.0 * 1e-3;

    // Legacy default (the GUI): the stand-in still reads as steel, flagged `default`.
    json legacy = doc_eval_mass(asmid, 0);
    CHECK(legacy.at("mass_g").get<double>() == Approx(v_cm3 * (1.89 + 7.85)).epsilon(1e-6));
    // measure_part's mode: no invented density — the stand-in is unweighed and named.
    json m = doc_eval_mass(asmid, 0, std::nullopt, false);
    CHECK(m.at("mass_g").get<double>() == Approx(v_cm3 * 1.89).epsilon(1e-6));
    CHECK(m.at("volume_mm3").get<double>() == Approx(2 * v_cm3 * 1000.0).epsilon(1e-6));
    CHECK(m.at("mass_complete") == false);
    REQUIRE(m.at("unweighed").size() == 1);
    CHECK(m["unweighed"][0]["component"]["name"] == "lipo");
    CHECK(m["bodies"][1]["weighed"] == false);
    CHECK(m["bodies"][1]["mass_g"].is_null());
    CHECK(m["bodies"][1]["material"]["source"] == "none");
    CHECK(m["bodies"][0]["material"]["key"] == "FR-4");

    // An assembly has no material of its own: refused, naming the components.
    CHECK_THROWS_WITH_AS(doc_apply_ops(asmid, -1, json::array({{{"op", "set_material"},
                                                                {"key", "LiPo"}}}), false),
                         doctest::Contains("needs id:<component id>"), OpError);
    CHECK_THROWS_WITH_AS(doc_apply_ops(asmid, -1, json::array({{{"op", "set_material"},
                                                                {"key", "LiPo"}, {"id", "k9"}}}),
                                       false),
                         doctest::Contains("no component 'k9'"), OpError);
    // A component material resolves the alias to the registry density and paints the stand-in.
    json r = doc_apply_ops(asmid, -1, json::array({{{"op", "set_material"},
                                                     {"key", "lipo battery"}, {"id", "k2"}}}), false);
    CHECK(r.at("tree").at("components").at(1).at("material").at("key") == "lipo battery");
    m = doc_eval_mass(asmid, 0, std::nullopt, false);
    CHECK_FALSE(m.contains("unweighed"));
    CHECK(m.at("mass_g").get<double>() == Approx(v_cm3 * (1.89 + 1.95)).epsilon(1e-6));
    CHECK(m["bodies"][1]["material"]["key"] == "lipo battery");
    CHECK(m["bodies"][1]["material"]["source"] == "component_material");
    const auto bodies = doc_tessellate_bodies(asmid);
    REQUIRE(bodies.size() == 2);
    const json fr4 = chudware::materials::appearance("FR-4");
    const json lipo = chudware::materials::appearance("LiPo");
    REQUIRE_FALSE(bodies[0].appearance_regions.empty());
    REQUIRE_FALSE(bodies[1].appearance_regions.empty());
    for (const auto& region : bodies[0].appearance_regions)
        check_look(region.color, region.metallic, region.roughness, fr4);
    for (const auto& region : bodies[1].appearance_regions)
        check_look(region.color, region.metallic, region.roughness, lipo);
    // Clearing the component material returns it to unweighed.
    doc_apply_ops(asmid, -1, json::array({{{"op", "set_material"}, {"key", nullptr},
                                           {"id", "k2"}}}), false);
    m = doc_eval_mass(asmid, 0, std::nullopt, false);
    CHECK(m.at("mass_complete") == false);
}

TEST_CASE("opening a teammate's file keeps this machine's build locally and leaves the file alone") {
    // Two machines sign caches with different keys. Opening a file saved on the other one
    // verifies it by a rebuild, which this machine keeps in its own state directory instead
    // of re-signing the file: the file stays byte-identical in the shared repository, and
    // the next open here is verified with nothing re-solved.
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    AppearanceFiles files("attest");
    drain_background_tasks();
    struct StateDirectory {
        bool had_previous = false;
        std::string previous;
        StateDirectory() {
            if (const char* value = std::getenv("CHUDWARE_CELL_STATE")) {
                had_previous = true;
                previous = value;
            }
        }
        void use(const fs::path& path) {
            if (chudware::test::setEnvironment("CHUDWARE_CELL_STATE", path.string().c_str()) != 0)
                throw std::runtime_error("cannot isolate cache provenance");
        }
        ~StateDirectory() {
            drain_background_tasks();
            chudware::test::setOrUnsetEnvironment(
                "CHUDWARE_CELL_STATE", had_previous ? previous.c_str() : nullptr);
        }
    } state;
    const auto alice = files.dir / "alice", bob = files.dir / "bob";
    const auto path = files.dir / "shared.step+";
    auto bytes = [&path] {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };

    state.use(alice);
    const std::string authored = make_box_doc();
    doc_save(authored, path.string());
    REQUIRE(doc_close(authored));
    drain_background_tasks();
    const std::string shared = bytes();

    state.use(bob);
    const json first = doc_open(path.string());
    CHECK(first.at("cache_hit") == true);
    CHECK(first.at("cache_trust") == "unverified");
    CHECK(first.at("cache_verification_pending") == true);
    drain_background_tasks();
    const std::string first_id = first.at("doc_id");
    const json verified = doc_activate(first_id);
    CHECK(verified.at("cache_trust") == "verified");
    REQUIRE(verified.contains("cache_verification"));
    CHECK(verified.at("cache_verification").at("mismatch") == false);
    CHECK(verified.at("cache_verification").at("writeback").at("written") == false);
    CHECK(verified.at("cache_verification").at("writeback").at("reason") == "kept_locally");
    REQUIRE(doc_close(first_id));
    CHECK(bytes() == shared);
    CHECK(std::distance(fs::directory_iterator(bob / "cache-local"),
                        fs::directory_iterator()) == 1);

    const json again = doc_open(path.string());
    CHECK(again.at("cache_hit") == true);
    CHECK(again.at("cache_trust") == "verified");
    CHECK(again.at("cache_verification_pending") == false);
    REQUIRE(doc_close(again.at("doc_id").get<std::string>()));

    state.use(alice);  // still Alice's own signature
    const json home = doc_open(path.string());
    CHECK(home.at("cache_trust") == "verified");
    REQUIRE(doc_close(home.at("doc_id").get<std::string>()));
    drain_background_tasks();
    CHECK(bytes() == shared);
}

TEST_CASE("opening a teammate's assembly leaves the assembly and its part files alone") {
    using namespace chudware::doc;
    namespace fs = std::filesystem;
    AppearanceFiles files("attest-asm");
    drain_background_tasks();
    struct StateDirectory {
        bool had_previous = false;
        std::string previous;
        StateDirectory() {
            if (const char* value = std::getenv("CHUDWARE_CELL_STATE")) {
                had_previous = true;
                previous = value;
            }
        }
        void use(const fs::path& path) {
            if (chudware::test::setEnvironment("CHUDWARE_CELL_STATE", path.string().c_str()) != 0)
                throw std::runtime_error("cannot isolate cache provenance");
        }
        ~StateDirectory() {
            drain_background_tasks();
            chudware::test::setOrUnsetEnvironment(
                "CHUDWARE_CELL_STATE", had_previous ? previous.c_str() : nullptr);
        }
    } state;
    auto bytes = [](const fs::path& file) {
        std::ifstream in(file, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const auto leaf = files.dir / "leaf.step+", top = files.dir / "top.step+";

    state.use(files.dir / "alice");
    const std::string part = make_box_doc();
    doc_save(part, leaf.string());
    REQUIRE(doc_close(part));
    const std::string assembly = doc_new("assembly", "SharedAssembly").at("doc_id");
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", leaf.string()}}}, {"fixed", true}},
    }), false);
    REQUIRE(doc_save(assembly, top.string()).at("cache").at("written") == true);
    REQUIRE(doc_close(assembly));
    drain_background_tasks();
    const std::string leaf_bytes = bytes(leaf), top_bytes = bytes(top);

    state.use(files.dir / "bob");
    for (int open = 0; open < 2; ++open) {
        const json opened = doc_open(top.string());
        const std::string id = opened.at("doc_id");
        CHECK(opened.at("cache_hit") == true);
        CHECK(opened.at("cache_trust") == (open == 0 ? "unverified" : "verified"));
        drain_background_tasks();
        const json activated = doc_activate(id);
        CHECK(activated.at("cache_trust") == "verified");
        if (open == 0)
            CHECK(activated.at("cache_verification").at("writeback").at("reason") == "kept_locally");
        REQUIRE(doc_close(id));
        drain_background_tasks();
        CHECK(bytes(leaf) == leaf_bytes);
        CHECK(bytes(top) == top_bytes);
    }
}
