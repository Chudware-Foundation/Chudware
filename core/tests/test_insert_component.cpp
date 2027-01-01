// Assembly component insertion — proves asm_insert_component places a component
// into an assembly document and that it appears in the tree.
//
// Mirrors the host Insert Component flow (new assembly → insert source path) at
// the core/doc layer so the insert contract is locked without a GUI harness.
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <TopoDS_Shape.hxx>
#include <Standard_Version.hxx>
#include <gp.hxx>
#include <gp_Ax2.hxx>
#include <gp_Pnt.hxx>

#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/formats.h"
#include "doc/session.h"
#include "doc/selectors.h"
#include "doc/stepplus.h"
#include "util/aicm_handoff.h"

using nlohmann::json;
namespace fs = std::filesystem;
namespace doc = chudware::doc;

namespace {
fs::path tmp(const std::string& name) {
    return fs::temp_directory_path() / ("chudware_asmins_" + name);
}

void close_session_when_idle(const std::string& id) {
    if (id.empty()) return;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        try {
            CHECK_MESSAGE(doc::doc_close(id), "failed to close ", id);
            return;
        } catch (const doc::OpError& error) {
            if (error.code != "doc_busy" || std::chrono::steady_clock::now() >= deadline) {
                CHECK_MESSAGE(false, "failed to close ", id, ": ", error.what());
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } catch (const std::exception& error) {
            CHECK_MESSAGE(false, "failed to close ", id, ": ", error.what());
            return;
        }
    }
}

// 16-value row-major identity with a translation on X.
json pose_tx(double tx) {
    return json::array({1.0, 0.0, 0.0, tx,
                        0.0, 1.0, 0.0, 0.0,
                        0.0, 0.0, 1.0, 0.0,
                        0.0, 0.0, 0.0, 1.0});
}

// A component's live 16-value transform out of the document tree.
std::vector<double> comp_transform(const std::string& did, const std::string& cid) {
    json resp = doc::doc_tree(did);
    const json& body = resp.contains("tree") ? resp["tree"] : resp;
    REQUIRE(body.is_object());
    REQUIRE(body.contains("components"));
    for (const json& c : body["components"])
        if (c.value("id", std::string()) == cid) {
            REQUIRE(c.contains("transform"));
            REQUIRE(c["transform"].is_array());
            return c["transform"].get<std::vector<double>>();
        }
    REQUIRE_MESSAGE(false, "component not found in tree: ", cid);
    return {};
}

// Two 10-mm boxes inserted into a fresh assembly. Returns {doc_id, cid_a (fixed), cid_b}.
struct TwoComp { std::string doc_id, cid_a, cid_b; };

TwoComp two_component_assembly(const fs::path& a, const fs::path& b, const std::string& name) {
    doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 10.0).Shape()},
                       a.string(), "step");
    doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(40, 0, 0), 10.0, 10.0, 10.0).Shape()},
                       b.string(), "step");
    json nresp = doc::doc_new("assembly", name);
    const std::string did = nresp.at("doc_id").get<std::string>();
    json ops = json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", a.string()}}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", b.string()}}}},
    });
    json r = doc::doc_apply_ops(did, -1, ops, false);
    REQUIRE(!r.contains("code"));
    const json id_map = r.value("id_map", json::object());
    return {did, id_map.value("$0", std::string("k1")), id_map.value("$1", std::string("k2"))};
}
}  // namespace

// --- Insert a single component into a fresh assembly and verify it appears. ---
TEST_CASE("asm_insert_component places a component into the assembly tree") {
    fs::path part_step = tmp("part.step");
    doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 20.0, 15.0, 10.0).Shape()},
                       part_step.string(), "step");

    json nresp = doc::doc_new("assembly", "insert_comp_test");
    REQUIRE(nresp.contains("doc_id"));
    const std::string did = nresp.at("doc_id").get<std::string>();
    REQUIRE(!did.empty());

    // Empty assembly has zero components.
    {
        json tree = doc::doc_tree(did);
        REQUIRE(tree.is_object());
        // doc_tree returns {revision, tree, ...}; tolerate either shape.
        const json& body = tree.contains("tree") ? tree["tree"] : tree;
        if (body.is_object() && body.contains("components") && body["components"].is_array())
            CHECK(body["components"].empty());
    }

    // Insert the part — same op the host Insert Component dialog emits.
    json ops = json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_step.string()}}}},
    });
    json r = doc::doc_apply_ops(did, -1, ops, false);
    REQUIRE(!r.contains("code"));  // no error envelope
    const bool hasTreeOrRev = r.contains("tree") || r.contains("revision");
    REQUIRE(hasTreeOrRev);

    // Component must appear in the assembly tree with the source path preserved.
    json treeResp = doc::doc_tree(did);
    REQUIRE(treeResp.is_object());
    const json& body = treeResp.contains("tree") ? treeResp["tree"] : treeResp;
    REQUIRE(body.is_object());
    REQUIRE(body.contains("components"));
    REQUIRE(body["components"].is_array());
    REQUIRE(body["components"].size() == 1);

    const json& comp = body["components"][0];
    CHECK(comp.contains("id"));
    CHECK(!comp.value("id", std::string()).empty());
    CHECK(comp.value("fixed", false) == true);  // first component is auto-fixed
    REQUIRE(comp.contains("source"));
    REQUIRE(comp["source"].is_object());
    CHECK(comp["source"].value("path", std::string()) == part_step.string());
    // Name defaults to the source file stem.
    CHECK(comp.value("name", std::string()) == part_step.stem().string());

    // id_map from apply_ops should map $0 → the new component id.
    if (r.contains("id_map") && r["id_map"].is_object()) {
        const std::string mapped = r["id_map"].value("$0", std::string());
        if (!mapped.empty())
            CHECK(mapped == comp.value("id", std::string()));
    }

    // A second insert grows the component list (not fixed).
    fs::path part2 = tmp("peg.step");
    doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(30, 0, 0), 8.0, 8.0, 20.0).Shape()},
                       part2.string(), "step");
    json ops2 = json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part2.string()}}}},
    });
    json r2 = doc::doc_apply_ops(did, -1, ops2, false);
    REQUIRE(!r2.contains("code"));

    json tree2 = doc::doc_tree(did);
    const json& body2 = tree2.contains("tree") ? tree2["tree"] : tree2;
    REQUIRE(body2["components"].is_array());
    REQUIRE(body2["components"].size() == 2);
    CHECK(body2["components"][1].value("fixed", true) == false);
    CHECK(body2["components"][1].value("name", std::string()) == part2.stem().string());

    fs::remove(part_step);
    fs::remove(part2);
}

TEST_CASE("assembly face and edge queries keep the local owners across repeated multibody parts") {
    const auto part = tmp("pick_owners.step+");
    const auto saved = tmp("pick_owners_assembly.step+");
    struct Cleanup {
        fs::path part, saved;
        std::string id;
        ~Cleanup() {
            close_session_when_idle(id);
            std::error_code ec;
            fs::remove(part, ec);
            fs::remove(saved, ec);
        }
    } cleanup{part, saved, {}};
    doc::stepplus_save({{"schema", "aicad.part/1"}, {"features", json::array({
        {{"id", "base"}, {"type", "box"}, {"params", {
            {"length", 12}, {"width", 8}, {"height", 2}, {"mode", "new"}}}},
        {{"id", "post"}, {"type", "box"}, {"params", {
            {"length", 3}, {"width", 4}, {"height", 6}, {"at", {20, 0, 0}}, {"mode", "new"}}}}
    })}}, part.string(), {});
    const json assembly{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "k1"}, {"fixed", true}, {"source", {{"path", part.string()}}},
         {"transform", pose_tx(0)}},
        {{"id", "k2"}, {"fixed", true}, {"source", {{"path", part.string()}}},
         {"transform", pose_tx(50)}}
    })}};
    doc::stepplus_save(assembly, saved.string(), {});
    cleanup.id = doc::doc_open(saved.string(), false, true).at("doc_id").get<std::string>();
    for (const std::string kind : {"face", "edge"}) {
        const int per_box = kind == "face" ? 6 : 12;
        const json all = doc::doc_query(cleanup.id, {{"of", kind}}).at("matches");
        const json second = doc::doc_query(cleanup.id, {{"of", kind}, {"body_id", 2}}).at("matches");
        REQUIRE(all.size() == 4 * per_box);
        CHECK(doc::doc_query(cleanup.id, {{"of", kind}}).at("matches") == all);
        REQUIRE(second.size() == 2 * per_box);
        for (const auto& m : all) {
            const int topo = m.at("topo").get<int>();
            const int body = m.at("body").get<int>();
            const auto pick = doc::doc_resolve_pick(cleanup.id, body, kind, topo);
            CHECK(m.at("component") == (body == 1 ? "k1" : "k2"));
            CHECK(m.at("owner_feature") == (topo <= per_box ? "base" : "post"));
            CHECK(m.at("owner_feature") == pick.at("owner_feature"));
            if (body == 2)
                CHECK(m.at("owner_feature") == second.at(topo - 1).at("owner_feature"));
        }
    }
    const auto built = doc::compile_assembly(assembly);
    REQUIRE(built.bodies.size() == 2);
    const auto subset = doc::component_pick_owners(assembly, {}, built.bodies.back(),
                                                    "face", {9, 0, 1, 19, 9});
    CHECK(subset == std::vector<std::string>{"post", "", "base", "", "post"});

    // The copies of one part share their owners; a part of the same shape from another file does not.
    const fs::path other = tmp("insert_component_owner_twin.step+");
    struct Twin {
        fs::path file;
        std::string id;
        ~Twin() {
            if (!id.empty()) doc::doc_close(id);
            std::error_code ec;
            fs::remove(file, ec);
        }
    } twin{other, {}};
    doc::stepplus_save({{"schema", "aicad.part/1"}, {"features", json::array({
        {{"id", "sole"}, {"type", "box"}, {"params", {
            {"length", 12}, {"width", 8}, {"height", 2}, {"mode", "new"}}}},
        {{"id", "peg"}, {"type", "box"}, {"params", {
            {"length", 3}, {"width", 4}, {"height", 6}, {"at", {20, 0, 0}}, {"mode", "new"}}}}
    })}}, other.string(), {});
    twin.id = doc::doc_new("assembly", "twins").at("doc_id").get<std::string>();
    json inserts = json::array();
    for (const auto& [path, x] : {std::pair{part, 0.0}, {other, 50.0}, {part, 100.0}})
        inserts.push_back({{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}},
                           {"transform", pose_tx(x)}});
    doc::doc_apply_ops(twin.id, -1, inserts, false);
    const json mixed = doc::doc_query(twin.id, {{"of", "face"}}).at("matches");
    REQUIRE(mixed.size() == 36);
    for (const auto& m : mixed) {
        const bool first = m.at("topo").get<int>() <= 6;
        const bool from_other = m.at("body").get<int>() == 2;
        CHECK(m.at("owner_feature") == (from_other ? (first ? "sole" : "peg")
                                                   : (first ? "base" : "post")));
    }

    // A remembered owner must not outlive a change of the part it came from.
    doc::stepplus_save({{"schema", "aicad.part/1"}, {"features", json::array({
        {{"id", "slab"}, {"type", "box"}, {"params", {
            {"length", 14}, {"width", 8}, {"height", 2}, {"mode", "new"}}}}
    })}}, part.string(), {});
    const json changed = doc::doc_query(cleanup.id, {{"of", "face"}}).at("matches");
    REQUIRE(changed.size() == 12);
    for (const auto& m : changed) CHECK(m.at("owner_feature") == "slab");
}

TEST_CASE("missing component paths retain other geometry and usable assembly history") {
    const fs::path part = tmp("missing_source_part.brep");
    const fs::path saved = tmp("missing_source_assembly.step+");
    struct Cleanup {
        fs::path part, saved;
        std::vector<std::string> ids;
        ~Cleanup() {
            for (const auto& id : ids) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                for (;;) {
                    try {
                        CHECK_MESSAGE(doc::doc_close(id), "failed to close ", id);
                        break;
                    } catch (const doc::OpError& e) {
                        if (e.code != "doc_busy" || std::chrono::steady_clock::now() >= deadline) {
                            CHECK_MESSAGE(false, "failed to close ", id, ": ", e.what());
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    } catch (const std::exception& e) {
                        CHECK_MESSAGE(false, "failed to close ", id, ": ", e.what());
                        break;
                    }
                }
            }
            std::error_code ec;
            fs::remove(part, ec);
            fs::remove(saved, ec);
        }
    } cleanup{part, saved, {}};
    const auto write_box = [&] {
        doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()},
                           part.string(), "brep");
    };
    write_box();
    json invalid_source;
    SUBCASE("empty file path") { invalid_source = {{"path", ""}}; }
    SUBCASE("unsupported embedded component") { invalid_source = {{"embedded", "part-id"}}; }

    const std::string did = doc::doc_new("assembly", "missing_source_test").at("doc_id");
    cleanup.ids.push_back(did);
    const json valid = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part.string()}}}, {"fixed", true}}
    }), false);
    const json inserted = doc::doc_apply_ops(did, valid.at("revision").get<long>(), json::array({
        {{"op", "asm_insert_component"}, {"source", invalid_source}}
    }), false);
    CHECK(inserted.at("revision").get<long>() == valid.at("revision").get<long>() + 1);
    CHECK(inserted.at("tree").at("components")[1].at("source") == invalid_source);
    const auto check_partial = [&](const json& response) {
        const auto& rebuild = response.at("rebuild");
        // A failed component makes the assembly incomplete, not the mate solve unconverged.
        CHECK(rebuild.at("converged") == true);
        CHECK(rebuild.at("complete") == false);
        const auto& components = rebuild.at("components");
        REQUIRE(components.size() == 2);
        CHECK(components[0].at("ok") == true);
        CHECK(components[1].at("ok") == false);
        CHECK(components[1].at("error").get<std::string>().find("no source.path") !=
              std::string::npos);
        CHECK(doc::doc_tessellate_bodies(did).size() == 1);
    };
    check_partial(inserted);
    const auto fingerprints = doc::asm_component_fingerprints(inserted.at("tree"), {});
    REQUIRE(fingerprints.size() == 2);
    CHECK(fingerprints[1].at("path") == "");
    CHECK(doc::asm_fingerprints_match(inserted.at("tree"), {}, fingerprints));
    check_partial(doc::doc_activate(did));
    check_partial(doc::doc_rebuild(did));

    const json undone = doc::doc_undo(did);
    CHECK(undone.at("tree").at("components").size() == 1);
    CHECK(undone.at("rebuild").at("converged") == true);
    CHECK(undone.at("rebuild").at("complete") == true);
    CHECK(doc::doc_tessellate_bodies(did).size() == 1);
    check_partial(doc::doc_redo(did));

    // An invalid sibling must not mask changes to a real file dependency.
    REQUIRE(fs::remove(part));
    CHECK_FALSE(doc::asm_fingerprints_match(inserted.at("tree"), {}, fingerprints));
    const json missing = doc::doc_activate(did);
    REQUIRE(missing.at("rebuild").at("components").size() == 2);
    CHECK(missing.at("rebuild").at("components")[0].at("ok") == false);
    CHECK(missing.at("rebuild").at("components")[1].at("ok") == false);
    CHECK(doc::doc_tessellate_bodies(did).empty());
    write_box();
    check_partial(doc::doc_activate(did));

    doc::doc_save(did, saved.string());
    const json opened = doc::doc_open(saved.string());
    const std::string reopened = opened.at("doc_id");
    cleanup.ids.push_back(reopened);
    CHECK(opened.at("cache_hit") == false);
    CHECK(opened.at("cache_trust") == "verified");
    CHECK(opened.at("cache_verification_pending") == false);
    REQUIRE(opened.at("rebuild").at("components").size() == 2);
    CHECK(opened.at("rebuild").at("converged") == true);
    CHECK(opened.at("rebuild").at("complete") == false);
    CHECK(opened.at("rebuild").at("components")[0].at("ok") == true);
    CHECK(opened.at("rebuild").at("components")[1].at("ok") == false);
    CHECK(doc::doc_tessellate_bodies(reopened).size() == 1);
    const json activated = doc::doc_activate(reopened);
    CHECK(activated.at("rebuild").at("complete") == false);
    CHECK(activated.at("cache_verification_pending") == false);
}

TEST_CASE("nested assembly fingerprints retain missing source rows and real dependencies") {
    const fs::path part = tmp("nested_missing_source_part.brep");
    const fs::path child = tmp("nested_missing_source_child.step+");
    struct Cleanup {
        fs::path part, child;
        ~Cleanup() {
            std::error_code ec;
            fs::remove(part, ec);
            fs::remove(child, ec);
        }
    } cleanup{part, child};
    doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()},
                       part.string(), "brep");
    json invalid_source;
    SUBCASE("empty path") { invalid_source = {{"path", ""}}; }
    SUBCASE("embedded source") { invalid_source = {{"embedded", "part-id"}}; }
    const json nested{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "valid"}, {"fixed", true}, {"source", {{"path", part.string()}}}},
        {{"id", "invalid"}, {"source", invalid_source}}
    })}};
    doc::stepplus_save(nested, child.string(), {});
    const json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "nested"}, {"fixed", true}, {"source", {{"path", child.string()}}}}
    })}};
    const json fingerprints = doc::asm_component_fingerprints(root, {});
    REQUIRE(fingerprints.size() == 3);
    CHECK(fingerprints[2].at("path") == "");
    CHECK(doc::asm_fingerprints_match(root, {}, fingerprints));
    const auto built = doc::compile_assembly(root);
    REQUIRE(built.component_status.size() == 1);
    CHECK_FALSE(built.component_status[0].ok);
    REQUIRE(built.component_status[0].error.has_value());
    CHECK(built.component_status[0].error->find("no source.path") != std::string::npos);
    CHECK(built.converged);
    CHECK_FALSE(built.complete);
    CHECK(built.bodies.size() == 1);
    REQUIRE(fs::remove(part));
    CHECK_FALSE(doc::asm_fingerprints_match(root, {}, fingerprints));
    const auto missing = doc::compile_assembly(root);
    CHECK_FALSE(missing.complete);
    CHECK(missing.bodies.empty());
}

TEST_CASE("assembly edit and delete operations require string IDs atomically") {
    const fs::path pa = tmp("id_validation_a.step");
    const fs::path pb = tmp("id_validation_b.step");
    const TwoComp asm_ = two_component_assembly(pa, pb, "id_validation");
    struct Cleanup {
        std::string id;
        fs::path a, b;
        ~Cleanup() {
            doc::doc_close(id);
            std::error_code ec;
            fs::remove(a, ec);
            fs::remove(b, ec);
        }
    } cleanup{asm_.doc_id, pa, pb};

    const json refs = json::array({
        {{"component", asm_.cid_a},
         {"selector", {{"kind", "face"}, {"centroid", {5.0, 5.0, 10.0}}}}},
        {{"component", asm_.cid_b},
         {"selector", {{"kind", "face"}, {"centroid", {45.0, 5.0, 10.0}}}}},
    });
    const json added = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {
            {"type", "distance"}, {"value", {{"value", 30.0}, {"expr", nullptr}}},
            {"align", "aligned"}, {"refs", refs}}}}
    }), false);
    const std::string mid = added.at("id_map").at("$0").get<std::string>();
    const json before = doc::doc_tree(asm_.doc_id);
    const json component = before.at("tree").at("components").at(1);
    const json mate = before.at("tree").at("mates").at(0);
    const long revision = before.at("revision").get<long>();

    for (const std::string operation : {"asm_edit_component", "asm_delete_component",
                                        "asm_edit_mate", "asm_delete_mate"}) {
        const bool is_component = operation.find("component") != std::string::npos;
        const char* kind = is_component ? "component" : "mate";
        const json object_id = is_component ? component : mate;
        const std::vector<json> invalid_ids = {object_id, nullptr, 7, json::array({"k1"}), ""};
        std::vector<json> invalid_ops;
        for (const json& id : invalid_ids)
            invalid_ops.push_back({{"op", operation}, {"id", id}});
        invalid_ops.push_back({{"op", operation}});
        invalid_ops.push_back({{"op", operation}, {kind, is_component ? asm_.cid_b : mid}});

        for (const json& bad : invalid_ops) {
            INFO(operation, " ", bad.dump());
            try {
                doc::doc_apply_ops(asm_.doc_id, revision, json::array({
                    {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"name", "temporary"}},
                    bad
                }), false);
                FAIL("malformed assembly operation ID was accepted");
            } catch (const doc::OpError& error) {
                CHECK(error.code == "invalid_op");
                CHECK(error.detail.at("index") == 1);
                CHECK(error.detail.at("reason") == "bad_id");
                const std::string message = error.what();
                CHECK(message.find(operation) != std::string::npos);
                CHECK(message.find("'id'") != std::string::npos);
                CHECK(message.find(kind) != std::string::npos);
                CHECK(message.find("string") != std::string::npos);
            }
            CHECK(doc::doc_tree(asm_.doc_id) == before);
        }
    }

    const json edited = doc::doc_apply_ops(asm_.doc_id, revision, json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"name", "renamed"}},
        {{"op", "asm_edit_mate"}, {"id", mid}, {"suppressed", true}}
    }), false);
    CHECK(edited.at("tree").at("components").at(1).at("name") == "renamed");
    CHECK(edited.at("tree").at("mates").at(0).at("suppressed") == true);
    const json deleted = doc::doc_apply_ops(asm_.doc_id, edited.at("revision").get<long>(),
        json::array({
            {{"op", "asm_delete_mate"}, {"id", mid}},
            {{"op", "asm_delete_component"}, {"id", asm_.cid_b}}
        }), false);
    CHECK(deleted.at("tree").at("mates").empty());
    REQUIRE(deleted.at("tree").at("components").size() == 1);
    CHECK(deleted.at("tree").at("components").at(0).at("id") == asm_.cid_a);
}

TEST_CASE("asm_add_mate refuses an unknown mate type and lists the supported ones atomically") {
    const std::string did = doc::doc_new("assembly", "unknown_mate_type").at("doc_id");
    struct Cleanup {
        std::string id;
        ~Cleanup() { doc::doc_close(id); }
    } cleanup{did};
    const json before = doc::doc_tree(did);
    const long revision = before.at("revision").get<long>();

    for (const json& bad_type : {json("weld"), json(7), json()}) {
        json mate = {{"refs", json::array()}};
        if (!bad_type.is_null()) mate["type"] = bad_type;
        INFO(mate.dump());
        try {
            doc::doc_apply_ops(did, revision, json::array({
                {{"op", "asm_add_mate"}, {"mate", mate}}
            }), false);
            FAIL("an unknown mate type was accepted");
        } catch (const doc::OpError& error) {
            CHECK(error.code == "invalid_op");
            CHECK(error.detail.at("index") == 0);
            const auto types = error.detail.at("mate_types").get<std::vector<std::string>>();
            for (const std::string supported : {"gear", "hinge", "symmetric", "cam_follower"})
                CHECK(std::find(types.begin(), types.end(), supported) != types.end());
        }
        CHECK(doc::doc_tree(did) == before);
    }
}

TEST_CASE("asm_edit_mate replaces refs, rebinds frames and persists the solved mate") {
    const fs::path pa = tmp("edit_mate_refs_a.step");
    const fs::path pb = tmp("edit_mate_refs_b.step");
    const fs::path saved = tmp("edit_mate_refs.step+");
    const TwoComp asm_ = two_component_assembly(pa, pb, "edit_mate_refs");
    struct Cleanup {
        std::string id, reopened;
        fs::path a, b, saved;
        ~Cleanup() {
            close_session_when_idle(reopened);
            close_session_when_idle(id);
            std::error_code ec;
            fs::remove(a, ec);
            fs::remove(b, ec);
            fs::remove(saved, ec);
        }
    } cleanup{asm_.doc_id, "", pa, pb, saved};

    const json inserted = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", pb.string()}}},
         {"transform", pose_tx(10.0)}}
    }), false);
    const std::string cid_c = inserted.at("id_map").at("$0").get<std::string>();
    doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "eq_set"}, {"name", "mate_gap"}, {"expr", "30"}}
    }), false);
    json refs = json::array({
        {{"component", asm_.cid_a},
         {"selector", {{"kind", "face"}, {"centroid", {5.0, 5.0, 10.0}}}}},
        {{"component", asm_.cid_b},
         {"selector", {{"kind", "face"}, {"centroid", {45.0, 5.0, 10.0}}}}},
    });
    const json added = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {
            {"type", "distance"}, {"value", {{"value", 30.0}, {"expr", "mate_gap"}}},
            {"refs", refs}}}}
    }), false);
    const std::string mid = added.at("id_map").at("$0").get<std::string>();
    REQUIRE(added.at("rebuild").at("converged") == true);
    const json before = doc::doc_tree(asm_.doc_id);
    const json prior_b_pose = before.at("tree").at("components").at(1).at("transform");
    REQUIRE(before.at("tree").at("mates").at(0).at("reference_frames").at(asm_.cid_b) !=
            prior_b_pose);

    // Replacing a face on the SAME component must refresh its frame too.
    json bottom_refs = refs;
    bottom_refs[1]["selector"]["centroid"] = {45.0, 5.0, 0.0};
    const json edited = doc::doc_apply_ops(asm_.doc_id, before.at("revision").get<long>(),
        json::array({{{"op", "asm_edit_mate"}, {"id", mid}, {"refs", bottom_refs}}}), false);
    const json& edited_mate = edited.at("tree").at("mates").at(0);
    CHECK(edited_mate.at("refs") == bottom_refs);
    CHECK(edited_mate.at("value").at("expr") == "mate_gap");
    CHECK(edited_mate.at("reference_frames").at(asm_.cid_b) == prior_b_pose);
    CHECK(edited.at("rebuild").at("converged") == true);
    CHECK(edited.at("rebuild").at("mates").at(0).at("status") == "ok");
    const json& new_b_pose = edited.at("tree").at("components").at(1).at("transform");
    bool moved = false;
    for (std::size_t i = 0; i < 16; ++i)
        if (std::abs(new_b_pose[i].get<double>() - prior_b_pose[i].get<double>()) > 1e-5)
            moved = true;
    CHECK(moved);

    // A valid replacement can be authored while suppressed, and is resolved
    // and rebound before the later unsuppress triggers the actual solve.
    const json suppressed = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_edit_mate"}, {"id", mid}, {"refs", refs}, {"suppressed", true}}
    }), false);
    CHECK(suppressed.at("tree").at("mates").at(0).at("refs") == refs);
    CHECK(suppressed.at("tree").at("mates").at(0).at("reference_frames").at(asm_.cid_b) ==
          new_b_pose);
    CHECK(suppressed.at("rebuild").at("mates").at(0).at("status") == "suppressed");
    const json enabled = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_edit_mate"}, {"id", mid}, {"suppressed", false}}
    }), false);
    CHECK(enabled.at("rebuild").at("converged") == true);
    CHECK(enabled.at("rebuild").at("mates").at(0).at("status") == "ok");

    // Changing owner removes the old component's frame and binds the new one.
    bottom_refs[1]["component"] = cid_c;
    const json c_pose = enabled.at("tree").at("components").at(2).at("transform");
    const json replaced = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_edit_mate"}, {"id", mid}, {"refs", bottom_refs}}
    }), false);
    const json& replaced_mate = replaced.at("tree").at("mates").at(0);
    CHECK(replaced_mate.at("refs") == bottom_refs);
    const json& frames = replaced_mate.at("reference_frames");
    CHECK(frames.size() == 2);
    CHECK_FALSE(frames.contains(asm_.cid_b));
    CHECK(frames.at(cid_c) == c_pose);
    CHECK(replaced.at("rebuild").at("converged") == true);
    CHECK(replaced.at("rebuild").at("mates").at(0).at("status") == "ok");

    doc::doc_save(asm_.doc_id, saved.string());
    const json reopened = doc::doc_open(saved.string());
    cleanup.reopened = reopened.at("doc_id").get<std::string>();
    const json rebuilt = doc::doc_rebuild(cleanup.reopened);
    CHECK(rebuilt.at("tree").at("mates").at(0).at("refs") == bottom_refs);
    CHECK(rebuilt.at("tree").at("mates").at(0).at("reference_frames") == frames);
    CHECK(rebuilt.at("rebuild").at("converged") == true);
    CHECK(rebuilt.at("rebuild").at("mates").at(0).at("status") == "ok");
}

TEST_CASE("asm_edit_mate rejects invalid refs and unsupported keys atomically") {
    const fs::path pa = tmp("invalid_mate_refs_a.step");
    const fs::path pb = tmp("invalid_mate_refs_b.step");
    const TwoComp asm_ = two_component_assembly(pa, pb, "invalid_mate_refs");
    struct Cleanup {
        std::string id;
        fs::path a, b;
        ~Cleanup() {
            close_session_when_idle(id);
            std::error_code ec;
            fs::remove(a, ec);
            fs::remove(b, ec);
        }
    } cleanup{asm_.doc_id, pa, pb};
    const json refs = json::array({
        {{"component", asm_.cid_a},
         {"selector", {{"kind", "face"}, {"centroid", {5.0, 5.0, 10.0}}}}},
        {{"component", asm_.cid_b},
         {"selector", {{"kind", "face"}, {"centroid", {45.0, 5.0, 10.0}}}}},
    });
    const json added = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {
            {"type", "distance"}, {"value", {{"value", 30.0}, {"expr", nullptr}}},
            {"refs", refs}}}}
    }), false);
    const std::string mid = added.at("id_map").at("$0").get<std::string>();
    const json before = doc::doc_tree(asm_.doc_id);
    const long revision = before.at("revision").get<long>();

    std::vector<json> invalid_refs = {
        nullptr, "not a list", json::object(), json::array(),
        json::array({refs[0]}), json::array({nullptr, refs[1]})
    };
    json bad = refs;
    bad[1]["component"] = "k9999";
    invalid_refs.push_back(bad);
    bad = refs;
    bad[1]["component"] = 7;
    invalid_refs.push_back(bad);
    bad = refs;
    bad[1].erase("selector");
    bad[1]["query"] = {{"kind", "face"}};
    invalid_refs.push_back(bad);
    bad = refs;
    bad[1]["selector"] = {{"kind", "face"}};
    invalid_refs.push_back(bad);
    bad = refs;
    bad[1]["selector"]["centroid"] = {1e9, 1e9, 1e9};
    invalid_refs.push_back(bad);
    bad = refs;
    bad[1]["selector"] = {{"kind", "body"}, {"owner_feature", "f1"}};
    invalid_refs.push_back(bad);

    for (const json& invalid : invalid_refs) {
        INFO(invalid.dump());
        try {
            doc::doc_apply_ops(asm_.doc_id, revision, json::array({
                {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"name", "temporary"}},
                {{"op", "asm_edit_mate"}, {"id", mid}, {"refs", invalid},
                 {"value", {{"value", 60.0}}}, {"suppressed", true}}
            }), false);
            FAIL("invalid replacement refs were accepted");
        } catch (const doc::OpError& error) {
            CHECK(error.code == "invalid_op");
            CHECK(error.detail.at("index") == 1);
            CHECK(std::string(error.what()).find("asm_edit_mate") != std::string::npos);
        }
        CHECK(doc::doc_tree(asm_.doc_id) == before);
    }

    const json unsupported = {{"refz", refs}, {"type", "lock"},
                              {"reference_frames", json::object()}, {"unexpected", nullptr}};
    for (auto it = unsupported.begin(); it != unsupported.end(); ++it) {
        INFO(it.key());
        json operation = {{"op", "asm_edit_mate"}, {"id", mid}, {"refs", refs}};
        operation[it.key()] = it.value();
        try {
            doc::doc_apply_ops(asm_.doc_id, revision, json::array({operation}), false);
            FAIL("unsupported mate edit key was accepted");
        } catch (const doc::OpError& error) {
            CHECK(error.code == "invalid_op");
            CHECK(error.detail.at("index") == 0);
            CHECK(error.detail.at("key") == it.key());
            CHECK(std::string(error.what()).find(it.key()) != std::string::npos);
        }
        CHECK(doc::doc_tree(asm_.doc_id) == before);
    }

    // Active mates cannot resolve a suppressed component. A suppressed mate
    // can still be staged against that component after probing its geometry.
    const json disabled = doc::doc_apply_ops(asm_.doc_id, revision, json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"suppressed", true}}
    }), false);
    const json before_inactive = doc::doc_tree(asm_.doc_id);
    try {
        doc::doc_apply_ops(asm_.doc_id, disabled.at("revision").get<long>(), json::array({
            {{"op", "asm_edit_mate"}, {"id", mid}, {"refs", refs}}
        }), false);
        FAIL("active mate accepted a reference to a suppressed component");
    } catch (const doc::OpError& error) {
        CHECK(error.code == "invalid_op");
        CHECK(std::string(error.what()).find("refs[1]") != std::string::npos);
    }
    CHECK(doc::doc_tree(asm_.doc_id) == before_inactive);
    const json staged = doc::doc_apply_ops(asm_.doc_id, disabled.at("revision").get<long>(),
        json::array({{{"op", "asm_edit_mate"}, {"id", mid}, {"refs", refs},
                      {"suppressed", true}}}), false);
    CHECK(staged.at("tree").at("mates").at(0).at("refs") == refs);
    CHECK(staged.at("rebuild").at("mates").at(0).at("status") == "suppressed");

    // Optional refs beyond the first pair also have to resolve.
    json angle_refs = refs;
    angle_refs.push_back(refs[0]);
    const json angle = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {
            {"type", "angle"}, {"value", {{"value", 0.0}, {"expr", nullptr}}},
            {"refs", angle_refs}, {"suppressed", true}}}}
    }), false);
    const std::string angle_id = angle.at("id_map").at("$0").get<std::string>();
    const json before_extra = doc::doc_tree(asm_.doc_id);
    angle_refs[2]["selector"]["centroid"] = {1e9, 1e9, 1e9};
    try {
        doc::doc_apply_ops(asm_.doc_id, before_extra.at("revision").get<long>(), json::array({
            {{"op", "asm_edit_mate"}, {"id", angle_id}, {"refs", angle_refs}}
        }), false);
        FAIL("dangling third mate ref was accepted");
    } catch (const doc::OpError& error) {
        CHECK(error.code == "invalid_op");
        CHECK(error.detail.at("dangling_refs") == json::array({"refs[2]"}));
        CHECK(std::string(error.what()).find("refs[2]") != std::string::npos);
    }
    CHECK(doc::doc_tree(asm_.doc_id) == before_extra);
}

TEST_CASE("asm_edit_mate resolves relative sources and an earlier same-batch component") {
    const fs::path dir = tmp("mate_ref_project");
    const fs::path part = dir / "mate_ref_box.step";
    fs::create_directories(dir);
    doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()},
                       part.string(), "step");
    const std::string did = doc::doc_new("assembly", "relative_mate_refs", false, dir.string())
                                .at("doc_id").get<std::string>();
    struct Cleanup {
        std::string id;
        fs::path part, dir;
        ~Cleanup() {
            close_session_when_idle(id);
            std::error_code ec;
            fs::remove(part, ec);
            fs::remove(dir, ec);
        }
    } cleanup{did, part, dir};

    const json inserted = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part.filename().string()}}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", part.filename().string()}}}}
    }), false);
    const std::string a = inserted.at("id_map").at("$0").get<std::string>();
    const std::string b = inserted.at("id_map").at("$1").get<std::string>();
    CHECK(a == "k1");
    CHECK(b == "k2");
    const json top = {{"kind", "face"}, {"centroid", {5.0, 5.0, 10.0}}};
    const json bottom = {{"kind", "face"}, {"centroid", {5.0, 5.0, 0.0}}};
    const json added = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {
            {"type", "distance"}, {"value", {{"value", 30.0}, {"expr", nullptr}}},
            {"refs", json::array({{{"component", a}, {"selector", top}},
                                  {{"component", b}, {"selector", top}}})}}}}
    }), false);
    const std::string mid = added.at("id_map").at("$0").get<std::string>();
    const json replacement = json::array({
        {{"component", a}, {"selector", top}},
        {{"component", "k3"}, {"selector", bottom}}
    });
    const json edited = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part.filename().string()}}},
         {"transform", pose_tx(20.0)}},
        {{"op", "asm_edit_mate"}, {"id", mid}, {"refs", replacement}}
    }), false);
    CHECK(edited.at("id_map").at("$0") == "k3");
    CHECK(edited.at("tree").at("mates").at(0).at("refs") == replacement);
    CHECK(edited.at("tree").at("mates").at(0).at("reference_frames").at("k3") == pose_tx(20.0));
    CHECK(edited.at("rebuild").at("converged") == true);
    CHECK(edited.at("rebuild").at("mates").at(0).at("status") == "ok");
}

// Re-posing an EXISTING component must stick. Every doc_apply_ops on an assembly runs
// rebuild_assembly -> mate::solve_mates, which seeds each component from the session's
// warm map (the previous solve's params) in preference to components[].transform and then
// writes the solved transforms back over the doc — so before the warm entry was
// invalidated, an authored transform was discarded by the very rebuild its own op
// triggered (inserts survived only because the new id was not in the map yet).
TEST_CASE("asm_edit_component transform survives the rebuild it triggers") {
    fs::path pa = tmp("edit_a.step");
    fs::path pb = tmp("edit_b.step");
    TwoComp asm_ = two_component_assembly(pa, pb, "edit_comp_test");

    // The floating component: authored pose, no mates to own it.
    json edit = json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"transform", pose_tx(111.0)}},
    });
    json er = doc::doc_apply_ops(asm_.doc_id, -1, edit, false);
    REQUIRE(!er.contains("code"));
    std::vector<double> tb = comp_transform(asm_.doc_id, asm_.cid_b);
    REQUIRE(tb.size() == 16);
    CHECK(std::abs(tb[3] - 111.0) < 1e-9);

    // A later, unrelated batch re-solves again — the pose must not revert.
    json rename = json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"name", "Lid"}},
    });
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, rename, false).contains("code"));
    tb = comp_transform(asm_.doc_id, asm_.cid_b);
    CHECK(std::abs(tb[3] - 111.0) < 1e-9);

    // The FIXED anchor too: its pose is authored, never solved (mate.cpp keeps a fixed
    // frame off the warm map entirely).
    json edit_anchor = json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_a}, {"transform", pose_tx(-25.0)}},
    });
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, edit_anchor, false).contains("code"));
    std::vector<double> ta = comp_transform(asm_.doc_id, asm_.cid_a);
    REQUIRE(ta.size() == 16);
    CHECK(std::abs(ta[3] + 25.0) < 1e-9);

    fs::remove(pa);
    fs::remove(pb);
}

// Grounded-frame drift, at the document layer. `rebuild_assembly` writes the solved
// transforms back over the doc, so whatever the mate solve returns for the GROUNDED
// component is what a save captures. The solver used to hand back the anchor's matrix
// re-derived from (t, exp-map w) — and a merged import's placement is authored from
// MEASURED axes, so its 3x3 block is orthonormal only to within the measurement and the
// round trip is a real re-pose: the rover's frame moved ~0.046 mm at its corners, which
// is what put a 73.7 mm3 frame<->hub overlap into an assembly whose transform-placed
// twin was clean. A fixed component's transform is a hard constraint; the rebuild must
// be a byte-for-byte no-op on it.
TEST_CASE("a grounded component's measured placement survives the rebuild unchanged") {
    fs::path pa = tmp("anchor_a.step");
    fs::path pb = tmp("anchor_b.step");
    TwoComp asm_ = two_component_assembly(pa, pb, "anchor_pose_test");

    // Authored from two measured axes 1e-4 rad off perpendicular, 0.6 m out.
    const json measured = json::array({1.0,   1.0e-4, 0.0, 610.0,
                                       0.0,   1.0,    0.0, -25.0,
                                       0.0,   0.0,    1.0, 40.0,
                                       0.0,   0.0,    0.0, 1.0});
    json edit = json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_a}, {"transform", measured}},
    });
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, edit, false).contains("code"));

    const std::vector<double> authored = measured.get<std::vector<double>>();
    std::vector<double> ta = comp_transform(asm_.doc_id, asm_.cid_a);
    REQUIRE(ta.size() == 16);
    for (size_t i = 0; i < authored.size(); ++i) CHECK(ta[i] == authored[i]);

    // And it stays put across further rebuilds, so a re-solve cannot walk the anchor.
    json touch = json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"transform", pose_tx(60.0)}},
    });
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, touch, false).contains("code"));
    ta = comp_transform(asm_.doc_id, asm_.cid_a);
    REQUIRE(ta.size() == 16);
    for (size_t i = 0; i < authored.size(); ++i) CHECK(ta[i] == authored[i]);

    fs::remove(pa);
    fs::remove(pb);
}

// The other half of the contract: for a MATED, unfixed component the transform is only a
// solver seed, so authoring it is an engine-level no-op — the component stays exactly on
// the mate solution. The warm entry is deliberately NOT dropped here: re-seeding the mate
// solve from an off-solution pose lands it in a different, tilted minimum rather than
// snapping back, so only a fixed or unmated component gets its seed invalidated.
TEST_CASE("a mated component's transform edit stays solver-owned") {
    fs::path pa = tmp("mated_a.step");
    fs::path pb = tmp("mated_b.step");
    TwoComp asm_ = two_component_assembly(pa, pb, "mated_edit_test");

    // Plane-distance mate between the two +Z faces (selectors are in each component's
    // own local geometry, so the second box's centroid is at x=45).
    json refs = json::array({
        {{"component", asm_.cid_a},
         {"selector", {{"kind", "face"}, {"centroid", json::array({5.0, 5.0, 10.0})}}}},
        {{"component", asm_.cid_b},
         {"selector", {{"kind", "face"}, {"centroid", json::array({45.0, 5.0, 10.0})}}}},
    });
    json add_mate = json::array({
        {{"op", "asm_add_mate"},
         {"mate", {{"type", "distance"},
                   {"value", {{"value", 30.0}, {"expr", nullptr}}},
                   {"align", "aligned"},
                   {"suppressed", false},
                   {"refs", refs}}}},
    });
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, add_mate, false).contains("code"));

    const std::vector<double> solved = comp_transform(asm_.doc_id, asm_.cid_b);
    REQUIRE(solved.size() == 16);

    // Author the solved pose displaced 7 mm along Z — the one direction the mate owns.
    std::vector<double> off = solved;
    off[11] += 7.0;
    json edit = json::array({
        {{"op", "asm_edit_component"}, {"id", asm_.cid_b}, {"transform", off}},
    });
    json resp = doc::doc_apply_ops(asm_.doc_id, -1, edit, false);
    REQUIRE(!resp.contains("code"));

    // Diagnostic: the rebuild that consumed the edit must itself report a healthy solve —
    // a pose that merely "looks unchanged" out of a conflicting/unresolved solve is not
    // the contract. The assembly rebuild reports per-mate status plus the doc-level roll-up.
    const json rebuild = resp.value("rebuild", json::object());
    CHECK(rebuild.value("over_defined", true) == false);
    CHECK(rebuild.value("doc_status", json::object()).value("mates", std::string()) == "ok");
    REQUIRE(rebuild.value("mates", json::array()).size() == 1);
    for (const json& ms : rebuild["mates"]) CHECK(ms.value("status", std::string()) == "ok");
    // …and it now carries the solve's own verdict plus a per-mate residual, which is what
    // the agent-facing reply reads. Before this, an assembly rebuild reported nothing but
    // ok/over — a solve that never converged still said `mates: "ok"`.
    CHECK(rebuild.value("converged", false) == true);
    CHECK(rebuild.value("max_residual", 1.0) <= rebuild.value("tolerance", 0.0));
    CHECK(rebuild["mates"][0].contains("residual"));
    CHECK(rebuild["mates"][0].value("residual", 1.0) <= rebuild.value("tolerance", 0.0));
    for (const json& cs : rebuild.value("components", json::array()))
        CHECK(cs.value("ok", false) == true);

    const std::vector<double> after = comp_transform(asm_.doc_id, asm_.cid_b);
    REQUIRE(after.size() == 16);
    // Back on the mate solution, not at the authored offset.
    CHECK(std::abs(after[11] - solved[11]) < 1e-4);
    CHECK(std::abs(after[11] - off[11]) > 1.0);
    for (int i = 0; i < 16; ++i) CHECK(std::abs(after[i] - solved[i]) < 1e-4);

    fs::remove(pa);
    fs::remove(pb);
}

// A network no pose can satisfy must SAY SO, and say which mate. A design
// session once spent hours bisecting a 20-mate rover assembly by hand because the
// rebuild reported only `mates: "ok"` / `"over"` and the poses had been scattered by the
// solver's own restart escape, so there was nothing to read the failure off.
TEST_CASE("an unsatisfiable mate network is reported, named and bounded") {
    fs::path pa = tmp("conflict_a.step");
    fs::path pb = tmp("conflict_b.step");
    TwoComp asm_ = two_component_assembly(pa, pb, "mate_conflict_test");

    auto face_refs = []() {
        return json::array({
            {{"component", ""}, {"selector", {{"kind", "face"},
                                              {"centroid", json::array({5.0, 5.0, 10.0})}}}},
            {{"component", ""}, {"selector", {{"kind", "face"},
                                              {"centroid", json::array({45.0, 5.0, 10.0})}}}},
        });
    };
    auto distance_mate = [&](double value) {
        json refs = face_refs();
        refs[0]["component"] = asm_.cid_a;
        refs[1]["component"] = asm_.cid_b;
        return json{{"op", "asm_add_mate"},
                    {"mate", {{"type", "distance"},
                              {"value", {{"value", value}, {"expr", nullptr}}},
                              {"align", "aligned"},
                              {"suppressed", false},
                              {"refs", refs}}}};
    };
    // Two distances on the SAME face pair, 30 mm apart in what they demand.
    json ops = json::array({distance_mate(30.0), distance_mate(60.0)});
    json resp = doc::doc_apply_ops(asm_.doc_id, -1, ops, false);
    REQUIRE(!resp.contains("code"));

    const json rebuild = resp.value("rebuild", json::object());
    CHECK(rebuild.value("converged", true) == false);
    // The reply names the offender and quantifies it: the two demands split the difference,
    // so each carries half of the 30 mm disagreement.
    const std::string worst = rebuild.value("worst_mate", std::string());
    CHECK(!worst.empty());
    CHECK(rebuild.value("max_residual", 0.0) == doctest::Approx(15.0).epsilon(0.01));
    REQUIRE(rebuild.value("mates", json::array()).size() == 2);
    bool named = false;
    for (const json& ms : rebuild["mates"]) {
        CHECK(ms.value("residual", 0.0) == doctest::Approx(15.0).epsilon(0.01));
        if (ms.value("id", std::string()) == worst) named = true;
    }
    CHECK(named);

    // And the components are still where the document put them: the unsolvable network
    // leaves the assembly readable instead of scattering it.
    const std::vector<double> tb = comp_transform(asm_.doc_id, asm_.cid_b);
    REQUIRE(tb.size() == 16);
    CHECK(std::abs(tb[3]) < 50.0);
    CHECK(std::abs(tb[7]) < 50.0);
    CHECK(std::abs(tb[11]) < 50.0);

    fs::remove(pa);
    fs::remove(pb);
}

TEST_CASE("legacy split-face caches cannot override queried component topology") {
    // A geometry-semantic change can merge coplanar faces without changing the
    // document or OCCT version. Reproduce the old hub-cache disagreement with a
    // simple plate: the old BREP has two top faces; the current feature has one.
    const TopoDS_Shape left =
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 2.0).Shape();
    const TopoDS_Shape right =
        BRepPrimAPI_MakeBox(gp_Pnt(10, 0, 0), 10.0, 10.0, 2.0).Shape();
    BRepAlgoAPI_Fuse fuse(left, right);  // deliberately no same-domain unification
    REQUIRE(fuse.IsDone());
    const TopoDS_Shape split = fuse.Shape();
    const json part = {
        {"schema", "aicad.part/1"}, {"id", "legacy-plate"}, {"name", "Plate"},
        {"units", {{"system", "MMGS"}}},
        {"features", json::array({
            {{"id", "f1"}, {"name", "Plate"}, {"type", "box"}, {"suppressed", false},
             {"params", {{"length", 20.0}, {"width", 10.0}, {"height", 2.0},
                         {"centered", false}}},
             {"refs", json::object()}}
        })}};
    const json header = {
        {"engine", "chudware-geomcache/1;occt=" OCC_VERSION_COMPLETE},
        {"doc_hash", doc::stepplus_doc_hash(part)}, {"solved", true}};
    const fs::path path = tmp("legacy_split_faces.step+");
    struct Cleanup {
        fs::path path;
        std::string doc_id;
        ~Cleanup() {
            if (!doc_id.empty()) doc::doc_close(doc_id);
            std::error_code ec;
            fs::remove(path, ec);
        }
    } cleanup{path, {}};
    doc::stepplus_save(part, path.string(),
        {{"cache.json", header.dump()}, {"cache.brep", doc::brep_cache_encode({split})}});

    cleanup.doc_id = doc::doc_open(path.string(), /*as_solid=*/false, /*detach_path=*/true)
                         .at("doc_id").get<std::string>();
    const json query = doc::doc_query(cleanup.doc_id,
        {{"of", "face"}, {"surf", "plane"}, {"side", "top"},
         {"pick", "largest"}, {"count", 1}});
    REQUIRE(query.at("matches").size() == 1);
    const json selector = query.at("matches").at(0);
    REQUIRE(selector.at("area_or_len").get<double>() == doctest::Approx(200.0));
    // Control: it is genuinely ambiguous against the obsolete split topology.
    // The fix must invalidate that snapshot, not relax selector resolution.
    CHECK_FALSE(doc::resolve(selector, doc::describe_faces(split), std::sqrt(504.0)).index);

    const json assembly = {
        {"schema", "aicad.asm/1"},
        {"components", json::array({
            {{"id", "fixed"}, {"name", "Fixed"}, {"fixed", true},
             {"source", {{"path", path.string()}}}, {"transform", pose_tx(0)}},
            {{"id", "moving"}, {"name", "Moving"}, {"fixed", false},
             {"source", {{"path", path.string()}}}, {"transform", pose_tx(40)}}
        })},
        {"mates", json::array({
            {{"id", "lock"}, {"type", "lock"}, {"refs", json::array({
                {{"component", "fixed"}, {"selector", selector}},
                {{"component", "moving"}, {"selector", selector}}
            })}}
        })}};
    const auto result = doc::compile_assembly(assembly);
    REQUIRE(result.component_status.size() == 2);
    for (const auto& component : result.component_status) REQUIRE(component.ok);
    REQUIRE(result.mate_status.size() == 1);
    CHECK(result.mate_status.front().dangling_refs.empty());
    CHECK(result.mate_status.front().status == "ok");
    REQUIRE(result.converged);
    CHECK(result.dof == 0);
    CHECK(result.max_residual <= result.tolerance);
    const auto& moved = result.transforms.at("moving");
    CHECK(std::abs(moved[3] - 40.0) < 1e-7);  // lock preserves the authored relative pose
    CHECK(std::abs(moved[7]) < 1e-7);
    CHECK(std::abs(moved[11]) < 1e-7);
}

namespace {
// The load error of the first failed component after one asm_insert_component op, or ""
// when every component loaded. A thrown rejection counts as the error too.
std::string insert_error(const std::string& did, const std::string& source_path) {
    try {
        const json r = doc::doc_apply_ops(did, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", source_path}}}}}), false);
        for (const json& row : r.at("rebuild").at("feature_status"))
            if (!row.value("ok", true))
                return row.value("error", std::string("component failed without an error"));
        return {};
    } catch (const std::exception& e) {
        return e.what();
    }
}
}  // namespace

// 2026-10-10 six-axis trace: sources copied from a SAVED assembly (`parts/redesign/x.step+`,
// relative to its file) into a NEW unsaved assembly resolved against hostd's cwd and
// failed "doc_open: no such file: $HOME/parts/...". An unsaved assembly resolves
// relative sources against the project folder doc_new received, never the process cwd.
TEST_CASE("unsaved assembly resolves relative component sources against its project folder") {
    const fs::path project = tmp("relative_source_project");
    fs::remove_all(project);
    fs::create_directories(project / "parts");
    doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 10.0).Shape()},
                       (project / "parts/box.step").string(), "step");
    std::vector<std::string> opened;
    struct Cleanup {
        std::vector<std::string>& ids; fs::path dir;
        ~Cleanup() {
            for (const std::string& id : ids) doc::doc_close(id);
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{opened, project};

    const std::string did = doc::doc_new("assembly", "relative_source_asm", false,
                                         project.string()).at("doc_id").get<std::string>();
    opened.push_back(did);
    const json tree = doc::doc_tree(did);
    CHECK(tree.at("component_source_base") == project.lexically_normal().string());

    // The relative source builds, and the document stores it exactly as given.
    CHECK(insert_error(did, "parts/box.step").empty());
    const json comps = doc::doc_tree(did).at("tree").at("components");
    REQUIRE(comps.size() == 1);
    CHECK(comps[0].at("source").at("path") == "parts/box.step");
    CHECK(doc::doc_bbox(did).at("max").at(0).get<double>() == doctest::Approx(10.0));

    // Save keeps the existing convention: a source under the assembly folder stays relative.
    doc::doc_save(did, (project / "relative_source_asm.step+").string());
    const json saved = doc::stepplus_read_document((project / "relative_source_asm.step+").string());
    REQUIRE(saved.at("components").size() == 1);
    CHECK(saved["components"][0].at("source").at("path") == "parts/box.step");

    // A missing file names the resolved absolute path and the base folder.
    const std::string missing = insert_error(did, "parts/absent.step");
    CHECK(missing.find((project / "parts/absent.step").lexically_normal().string()) !=
          std::string::npos);
    CHECK(missing.find("base folder '" + project.lexically_normal().string() + "'") !=
          std::string::npos);

    // No file and no project folder: refuse by name, never resolve against the cwd.
    const std::string loose = doc::doc_new("assembly", "relative_source_loose")
                                  .at("doc_id").get<std::string>();
    opened.push_back(loose);
    CHECK(doc::doc_tree(loose).at("component_source_base").is_null());
    const std::string refused = insert_error(loose, "parts/box.step");
    CHECK(refused.find("relative path") != std::string::npos);
    CHECK(refused.find(fs::current_path().string() + "/parts") == std::string::npos);

    // A relative project folder is a caller error, not a cwd guess.
    CHECK_THROWS(doc::doc_new("assembly", "relative_source_bad", false, "relative/project"));
}

// HERC rover audit: {"op":"rename","id":"k56",...} failed with "no feature 'k56'".
TEST_CASE("rename renames an assembly component by its k-id") {
    const fs::path part_step = tmp("rename_part.step");
    doc::export_bodies({BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 10.0, 10.0, 10.0).Shape()},
                       part_step.string(), "step");
    const std::string did = doc::doc_new("assembly", "rename_component")
                                .at("doc_id").get<std::string>();
    json r = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_step.string()}}}}}), false);
    REQUIRE(!r.contains("code"));
    const std::string kid = r.value("id_map", json::object()).value("$0", std::string("k1"));
    r = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "rename"}, {"id", kid}, {"name", "Left wheel"}}}), false);
    REQUIRE(!r.contains("code"));
    const json resp = doc::doc_tree(did);
    const json tree = resp.contains("tree") ? resp["tree"] : resp;
    bool renamed = false;
    for (const json& c : tree.at("components"))
        if (c.value("id", std::string()) == kid) renamed = c.value("name", std::string()) == "Left wheel";
    CHECK(renamed);
    std::string missing;
    try {
        doc::doc_apply_ops(did, -1, json::array({
            {{"op", "rename"}, {"id", "k999"}, {"name", "x"}}}), false);
    } catch (const doc::OpError& e) { missing = e.what(); }
    CHECK(missing.find("no feature or component 'k999'") != std::string::npos);
    close_session_when_idle(did);
}

// Fingerprinting stats and hashes each source file once per call, however many
// instances share it. Every instance row must still carry the file's current
// identity, so a change on disk to a shared file is detected for all of them: a
// native document edit (doc_hash), a non-native rewrite (size) and a bare touch (mtime),
// at the top level, inside a nested sub-assembly, and through an open assembly session.
TEST_CASE("a change to a component file shared by several instances is still detected") {
    const fs::path dir = tmp("shared_source_instances");
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    std::vector<std::string> opened;
    struct Cleanup {
        std::vector<std::string>& ids; fs::path dir;
        ~Cleanup() {
            for (const std::string& id : ids) close_session_when_idle(id);
            doc::drain_background_tasks();
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{opened, dir};
    const fs::path part = dir / "part.step+";
    const fs::path mesh = dir / "mesh.brep";
    const fs::path nested = dir / "nested.step+";
    const auto part_doc = [](double length) {
        return json{{"schema", "aicad.part/1"}, {"id", "shared-part"}, {"name", "Shared"},
                    {"units", {{"system", "MMGS"}}},
                    {"features", json::array({
                        {{"id", "f1"}, {"name", "Block"}, {"type", "box"}, {"suppressed", false},
                         {"params", {{"length", length}, {"width", 10.0}, {"height", 10.0},
                                     {"centered", false}}},
                         {"refs", json::object()}}})}};
    };
    doc::stepplus_save(part_doc(10.0), part.string(), {});
    doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()}, mesh.string(), "brep");
    doc::stepplus_save(json{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "n1"}, {"fixed", true}, {"source", {{"path", "part.step+"}}}},
        {{"id", "n2"}, {"source", {{"path", "part.step+"}}}}})}}, nested.string(), {});
    json components = json::array();
    for (int i = 0; i < 3; ++i)
        components.push_back({{"id", "p" + std::to_string(i)}, {"fixed", i == 0},
                              {"source", {{"path", "part.step+"}}}});
    for (int i = 0; i < 3; ++i)
        components.push_back({{"id", "m" + std::to_string(i)},
                              {"source", {{"path", "mesh.brep"}}}});
    components.push_back({{"id", "sub"}, {"source", {{"path", "nested.step+"}}}});
    const json root{{"schema", "aicad.asm/1"}, {"components", components}};
    const std::string base = dir.string();
    // Rows: 3 part, 3 mesh, nested, then the nested assembly's 2 part instances.
    const std::vector<std::size_t> part_rows{0, 1, 2, 7, 8}, mesh_rows{3, 4, 5};

    const json before = doc::asm_component_fingerprints(root, base);
    REQUIRE(before.size() == 9);
    for (std::size_t i : part_rows) {
        CHECK(before[i].at("path") == "part.step+");
        REQUIRE(before[i].contains("doc_hash"));
        CHECK(before[i] == before[0]);
    }
    for (std::size_t i : mesh_rows) {
        CHECK(before[i].at("path") == "mesh.brep");
        CHECK_FALSE(before[i].contains("doc_hash"));
        CHECK(before[i] == before[3]);
    }
    CHECK(doc::asm_fingerprints_match(root, base, before));
    CHECK(doc::asm_live_fingerprints_match(root, base, before));

    // A native document edit: every instance of the part, top level and nested, changes.
    doc::stepplus_save(part_doc(30.0), part.string(), {});
    CHECK_FALSE(doc::asm_fingerprints_match(root, base, before));
    CHECK_FALSE(doc::asm_live_fingerprints_match(root, base, before));
    const json edited = doc::asm_component_fingerprints(root, base);
    REQUIRE(edited.size() == 9);
    for (std::size_t i : part_rows) CHECK(edited[i].at("doc_hash") != before[i].at("doc_hash"));
    for (std::size_t i : mesh_rows) CHECK(edited[i] == before[i]);

    // A non-native rewrite with a different size.
    doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape(),
                        BRepPrimAPI_MakeBox(gp_Pnt(20, 0, 0), 5.0, 5.0, 5.0).Shape()},
                       mesh.string(), "brep");
    CHECK_FALSE(doc::asm_fingerprints_match(root, base, edited));
    const json rewritten = doc::asm_component_fingerprints(root, base);
    for (std::size_t i : mesh_rows) CHECK(rewritten[i].at("size") != edited[i].at("size"));
    CHECK(doc::asm_fingerprints_match(root, base, rewritten));

    // A bare touch, or a fresh clone on another machine or OS: same bytes, another
    // mtime. The content hash still matches, so the saved cache stays usable.
    fs::last_write_time(mesh, fs::last_write_time(mesh) + std::chrono::seconds(5));
    CHECK(doc::asm_fingerprints_match(root, base, rewritten));
    const json touched = doc::asm_component_fingerprints(root, base);
    for (std::size_t i : mesh_rows) {
        CHECK(touched[i].at("size") == rewritten[i].at("size"));
        CHECK(touched[i].at("mtime") != rewritten[i].at("mtime"));
        CHECK(touched[i].at("sha256") == rewritten[i].at("sha256"));
    }

    // An open assembly session: repeated edits keep matching until the shared file
    // changes, then the next edit rebuilds every instance from the new document.
    const std::string did = doc::doc_new("assembly", "shared_source_instances", false,
                                         base).at("doc_id").get<std::string>();
    opened.push_back(did);
    json ops = json::array();
    for (int i = 0; i < 3; ++i)
        ops.push_back({{"op", "asm_insert_component"}, {"source", {{"path", "part.step+"}}},
                       {"fixed", true}, {"transform", pose_tx(100.0 * i)}});
    json r = doc::doc_apply_ops(did, -1, ops, false);
    REQUIRE_MESSAGE(!r.contains("code"), r.dump());
    const std::string moved = r.at("id_map").at("$2").get<std::string>();
    doc::drain_background_tasks();  // let any build-state write-back to the part settle
    const auto check_status = [&](bool matches) {
        const auto status = doc::doc_asm_source_status(did);
        CHECK(status.at("matches") == matches);
        CHECK(status.at("status") == (matches ? "current" : "stale"));
        REQUIRE(status.at("sources").size() == 3);
        for (std::size_t i = 0; i < 3; ++i) {
            const auto& row = status.at("sources")[i];
            CHECK(row.at("changed") == !matches);
            CHECK(row.at("current") == status.at("current")[i]);
            CHECK(row.at("cached") == status.at("cached")[i]);
            CHECK(row.at("component") == r.at("tree").at("components")[i].at("id"));
        }
    };
    check_status(true);
    CHECK(doc::doc_bbox(did).at("max").at(0).get<double>() == doctest::Approx(230.0));

    const auto packet = [](const json& result) {
        chudware::aicm_handoff::Mapping reader;
        std::string error;
        const auto uri = result.at("tess").at("aicm_path").get<std::string>();
        if (!chudware::aicm_handoff::map(uri, reader, error)) throw std::runtime_error(error);
        return std::vector<std::uint8_t>(reader.data, reader.data + reader.size);
    };
    const auto initial = packet(r);
    REQUIRE(!initial.empty());
    const auto solved = doc::doc_solve_mates(did);
    CHECK(solved.at("revision") == r.at("revision"));
    CHECK(solved.at("tess") == r.at("tess"));
    CHECK(packet(solved) == initial);
    CHECK(packet(doc::doc_rebuild(did)) == initial);
    CHECK(packet(doc::doc_set_explode_state(did, true, 1.0)) != initial);
    CHECK(packet(doc::doc_set_explode_state(did, false, 0.0)) == initial);

    const auto stamp = fs::last_write_time(part);
    doc::stepplus_save(part_doc(50.0), part.string(), {});
    fs::last_write_time(part, stamp + std::chrono::seconds(2));
    check_status(false);
    r = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_edit_component"}, {"id", moved}, {"transform", pose_tx(300.0)}}}), false);
    REQUIRE_MESSAGE(!r.contains("code"), r.dump());
    check_status(true);
    CHECK(packet(r) != initial);
    CHECK(packet(doc::doc_solve_mates(did)) == packet(r));
    CHECK(doc::doc_bbox(did).at("max").at(0).get<double>() == doctest::Approx(350.0));
}

TEST_CASE("a concentric mate without align keeps a boss seated in a hole upright") {
    // The plate's hole and the motor's boss are modelled with opposite cylinder axis
    // senses (+Z and -Z), as an imported or independently modelled pair often is.
    const fs::path plate_path = tmp("concentric_plate.step");
    const fs::path motor_path = tmp("concentric_motor.step");
    const TopoDS_Shape plate = BRepAlgoAPI_Cut(
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 0), 40.0, 40.0, 5.0).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(20, 20, -1), gp::DZ()), 3.0, 7.0).Shape()).Shape();
    const TopoDS_Shape motor = BRepAlgoAPI_Fuse(
        BRepPrimAPI_MakeBox(gp_Pnt(0, 0, 10), 20.0, 20.0, 10.0).Shape(),
        BRepPrimAPI_MakeCylinder(gp_Ax2(gp_Pnt(10, 10, 10), -gp::DZ()), 3.0, 5.0).Shape()).Shape();
    doc::export_bodies({plate}, plate_path.string(), "step");
    doc::export_bodies({motor}, motor_path.string(), "step");
    const std::string did =
        doc::doc_new("assembly", "concentric_align").at("doc_id").get<std::string>();
    struct Cleanup {
        std::string id;
        fs::path a, b;
        ~Cleanup() {
            close_session_when_idle(id);
            std::error_code ec;
            fs::remove(a, ec);
            fs::remove(b, ec);
        }
    } cleanup{did, plate_path, motor_path};
    const json inserted = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", plate_path.string()}}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", motor_path.string()}}}},
    }), false);
    REQUIRE_MESSAGE(!inserted.contains("code"), inserted.dump());
    const std::string cid_plate = inserted.at("id_map").at("$0").get<std::string>();
    const std::string cid_motor = inserted.at("id_map").at("$1").get<std::string>();
    const json refs = json::array({
        {{"component", cid_plate}, {"selector", {{"kind", "face"}, {"surf", "cylinder"},
                                                 {"centroid", {20.0, 20.0, 2.5}}}}},
        {{"component", cid_motor}, {"selector", {{"kind", "face"}, {"surf", "cylinder"},
                                                 {"centroid", {10.0, 10.0, 7.5}}}}},
    });
    const json added = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {{"type", "concentric"}, {"refs", refs}}}}
    }), false);
    REQUIRE_MESSAGE(!added.contains("code"), added.dump());
    const std::string mid = added.at("id_map").at("$0").get<std::string>();
    const std::string chosen = added.at("tree").at("mates").at(0).at("align").get<std::string>();
    doc::doc_solve_mates(did, json(), -1);
    std::vector<double> pose = comp_transform(did, cid_motor);
    CHECK_MESSAGE(pose[10] == doctest::Approx(1.0), "align=", chosen, " flipped the motor");
    CHECK(pose[3] == doctest::Approx(10.0));
    CHECK(pose[7] == doctest::Approx(10.0));

    // The other branch is the one that turns the motor over, so the choice mattered.
    const std::string other = chosen == "aligned" ? "anti" : "aligned";
    const json flipped = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_edit_mate"}, {"id", mid}, {"align", other}}
    }), false);
    REQUIRE_MESSAGE(!flipped.contains("code"), flipped.dump());
    doc::doc_solve_mates(did, json(), -1);
    pose = comp_transform(did, cid_motor);
    CHECK(pose[10] == doctest::Approx(-1.0));

    // An explicit align is kept as given.
    const json explicit_mate = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {{"type", "concentric"}, {"align", other},
                                           {"suppressed", true}, {"refs", refs}}}}
    }), false);
    CHECK(explicit_mate.at("tree").at("mates").at(1).at("align") == other);
}

TEST_CASE("doc_solve_mates stores the fingerprint of a mate face accepted on drift") {
    // A plate's top face carries a coincident mate; a centred hole drilled later trims
    // it without moving its plane or SID. The solve accepts the drift, reports it and
    // writes the face's current fingerprint back into the mate.
    auto plate_doc = [](double hole_radius) {
        json features = json::array({
            {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
             {"params", {{"length", 40.0}, {"width", 40.0}, {"height", 5.0},
                         {"centered", false}, {"mode", "new"}}},
             {"refs", json::object()}}});
        if (hole_radius > 0)
            features.push_back(
                {{"id", "f2"}, {"name", "Hole"}, {"type", "cylinder"}, {"suppressed", false},
                 {"params", {{"radius", hole_radius}, {"height", 10.0}, {"centered", false},
                             {"at", {20.0, 20.0, -2.0}}, {"mode", "cut"}}},
                 {"refs", json::object()}});
        return json{{"schema", "aicad.part/1"}, {"id", "plate"}, {"name", "Plate"},
                    {"units", {{"system", "MMGS"}}}, {"features", features}};
    };
    const fs::path base_path = tmp("drift_base.step+");
    const fs::path lid_path = tmp("drift_lid.step+");
    doc::stepplus_save(plate_doc(0), base_path.string(), {});
    doc::stepplus_save(plate_doc(0), lid_path.string(), {});
    const auto plate = doc::compile_document(plate_doc(0), json::object());
    REQUIRE(plate.ok);
    json top, bottom;
    for (const auto& face : doc::describe_faces(plate.shapes[0]))
        if (face.surf == "plane" && face.rep_dir) {
            if (face.rep_dir->z() > 0.5) top = doc::make_selector(face);
            if (face.rep_dir->z() < -0.5) bottom = doc::make_selector(face);
        }
    REQUIRE(top.is_object());
    REQUIRE(bottom.is_object());
    const std::string did = doc::doc_new("assembly", "drift_refresh").at("doc_id").get<std::string>();
    struct Cleanup {
        std::string id;
        fs::path a, b;
        ~Cleanup() {
            close_session_when_idle(id);
            std::error_code ec;
            fs::remove(a, ec);
            fs::remove(b, ec);
        }
    } cleanup{did, base_path, lid_path};
    const json inserted = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", base_path.string()}}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", lid_path.string()}}},
         {"transform", json::array({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 9, 0, 0, 0, 1})}},
    }), false);
    REQUIRE_MESSAGE(!inserted.contains("code"), inserted.dump());
    const std::string cid_base = inserted.at("id_map").at("$0").get<std::string>();
    const std::string cid_lid = inserted.at("id_map").at("$1").get<std::string>();
    const json added = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_add_mate"}, {"mate", {{"type", "coincident"}, {"refs", json::array({
            {{"component", cid_base}, {"selector", top}},
            {{"component", cid_lid}, {"selector", bottom}}})}}}}
    }), false);
    REQUIRE_MESSAGE(!added.contains("code"), added.dump());
    doc::doc_solve_mates(did, json(), -1);

    const auto stamp = fs::last_write_time(base_path);
    doc::stepplus_save(plate_doc(2.0), base_path.string(), {});
    fs::last_write_time(base_path, stamp + std::chrono::seconds(2));
    const json solved = doc::doc_solve_mates(did, json(), -1);
    const json& row = solved.at("rebuild").at("mates").at(0);
    CHECK_MESSAGE(row.at("status") == "ok", row.dump());
    REQUIRE_MESSAGE(row.contains("reference_drift"), row.dump());
    CHECK(row.at("reference_drift").at(0).at("component") == cid_base);
    const json stored = doc::doc_tree(did).at("tree").at("mates").at(0).at("refs").at(0).at("selector");
    CHECK(stored.at("sid") == top.at("sid"));
    CHECK(stored.at("area_or_len").get<double>() ==
          doctest::Approx(1600.0 - M_PI * 4.0).epsilon(1e-4));
    CHECK(comp_transform(did, cid_lid)[11] == doctest::Approx(5.0));

    // The stored fingerprint now matches exactly: the next solve reports no drift.
    const json again = doc::doc_solve_mates(did, json(), -1);
    CHECK_FALSE(again.at("rebuild").at("mates").at(0).contains("reference_drift"));
}

TEST_CASE("a component that fails to rebuild leaves the mate solve converged and the assembly incomplete") {
    // Quadcopter demo: one prop failed to rebuild and solve_mates reported "did not
    // converge" with a max residual far below tolerance, and save_part skipped the
    // assembly cache as not_converged. The rebuild failure is reported on its own.
    const json plate{{"schema", "aicad.part/1"}, {"id", "plate"}, {"name", "Plate"},
                     {"units", {{"system", "MMGS"}}},
                     {"features", json::array({
                         {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
                          {"params", {{"length", 40.0}, {"width", 40.0}, {"height", 5.0},
                                      {"centered", false}, {"mode", "new"}}},
                          {"refs", json::object()}}})}};
    const fs::path base_path = tmp("incomplete_base.step+");
    const fs::path lid_path = tmp("incomplete_lid.step+");
    const fs::path prop_path = tmp("incomplete_prop.step+");
    const fs::path saved_path = tmp("incomplete_asm.step+");
    for (const fs::path& p : {base_path, lid_path, prop_path})
        doc::stepplus_save(plate, p.string(), {});
    const auto compiled = doc::compile_document(plate, json::object());
    REQUIRE(compiled.ok);
    json top, bottom;
    for (const auto& face : doc::describe_faces(compiled.shapes[0]))
        if (face.surf == "plane" && face.rep_dir) {
            if (face.rep_dir->z() > 0.5) top = doc::make_selector(face);
            if (face.rep_dir->z() < -0.5) bottom = doc::make_selector(face);
        }
    REQUIRE(top.is_object());
    REQUIRE(bottom.is_object());
    const std::string did = doc::doc_new("assembly", "incomplete").at("doc_id").get<std::string>();
    struct Cleanup {
        std::string id;
        std::vector<fs::path> files;
        ~Cleanup() {
            close_session_when_idle(id);
            std::error_code ec;
            for (const fs::path& p : files) fs::remove(p, ec);
        }
    } cleanup{did, {base_path, lid_path, prop_path, saved_path}};
    const json shifted = json::array({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 9, 0, 0, 0, 1});
    const json inserted = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", base_path.string()}}}},
        {{"op", "asm_insert_component"}, {"source", {{"path", lid_path.string()}}},
         {"transform", shifted}},
        {{"op", "asm_insert_component"}, {"source", {{"path", prop_path.string()}}},
         {"transform", shifted}},
    }), false);
    REQUIRE_MESSAGE(!inserted.contains("code"), inserted.dump());
    const std::string cid_base = inserted.at("id_map").at("$0").get<std::string>();
    const std::string cid_lid = inserted.at("id_map").at("$1").get<std::string>();
    const std::string cid_prop = inserted.at("id_map").at("$2").get<std::string>();
    auto stack = [&](const std::string& upper) {
        return json{{"op", "asm_add_mate"}, {"mate", {{"type", "coincident"}, {"refs", json::array({
            {{"component", cid_base}, {"selector", top}},
            {{"component", upper}, {"selector", bottom}}})}}}};
    };
    const json added = doc::doc_apply_ops(did, -1, json::array({stack(cid_lid), stack(cid_prop)}),
                                          false);
    REQUIRE_MESSAGE(!added.contains("code"), added.dump());
    const json before = doc::doc_solve_mates(did, json(), -1).at("rebuild");
    REQUIRE_MESSAGE(before.at("converged") == true, before.dump());
    CHECK(before.at("complete") == true);

    fs::remove(prop_path);
    const json rb = doc::doc_solve_mates(did, json(), -1).at("rebuild");
    CHECK_MESSAGE(rb.at("converged") == true, rb.dump());
    CHECK(rb.at("complete") == false);
    CHECK(rb.at("max_residual").get<double>() <= rb.at("tolerance").get<double>());
    for (const json& row : rb.at("components"))
        CHECK(row.at("ok") == (row.at("id") != cid_prop));
    int lost = 0;
    for (const json& row : rb.at("mates")) {
        if (row.at("status") == "unresolved") {
            ++lost;
            CHECK(row.value("on_failed_component", false));
        } else {
            CHECK(row.at("status") == "ok");
        }
    }
    CHECK(lost == 1);
    CHECK(comp_transform(did, cid_lid)[11] == doctest::Approx(5.0));

    // The cache is skipped for the failed component, not for a solve that never failed.
    const json saved = doc::doc_save(did, saved_path.string());
    CHECK_MESSAGE(saved.at("cache").value("skipped_reason", std::string()) == "component_failed",
                  saved.dump());
    CHECK(saved.at("cache").at("failed_components") == json::array({cid_prop}));
}

// One failing fillet made every mate solve of a robot arm rebuild its part for 22 s. The failure
// is remembered while the part is unchanged, but an explicit rebuild or a new open tries again.
TEST_CASE("a part with a failed feature is rebuilt once, not on every mate solve") {
    auto part = [](double radius) {
        return json{{"schema", "aicad.part/1"}, {"id", "p"}, {"name", "P"},
                    {"units", {{"system", "MMGS"}}},
                    {"features", json::array({
                        {{"id", "f1"}, {"name", "Box"}, {"type", "box"}, {"suppressed", false},
                         {"params", {{"length", 40.0}, {"width", 40.0}, {"height", 5.0},
                                     {"centered", false}, {"mode", "new"}}},
                         {"refs", json::object()}},
                        {{"id", "f2"}, {"name", "Rod"}, {"type", "cylinder"}, {"suppressed", false},
                         {"params", {{"radius", radius}, {"height", 5.0}, {"mode", "boss"}}},
                         {"refs", json::object()}}})}};
    };
    const fs::path path = tmp("failed_part.step+");
    const fs::path saved = tmp("failed_part_asm.step+");
    doc::stepplus_save(part(-1.0), path.string(), {});
    struct Cleanup {
        std::vector<std::string> ids;
        std::vector<fs::path> files;
        ~Cleanup() {
            for (const auto& id : ids) close_session_when_idle(id);
            std::error_code ec;
            for (const fs::path& p : files) fs::remove(p, ec);
        }
    } cleanup{{}, {path, saved}};
    const std::string did = doc::doc_new("assembly", "failed part").at("doc_id").get<std::string>();
    cleanup.ids.push_back(did);
    const json inserted = doc::doc_apply_ops(did, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}}}), false);
    REQUIRE_MESSAGE(!inserted.contains("code"), inserted.dump());
    REQUIRE(doc::doc_solve_mates(did, json(), -1).at("rebuild").at("complete") == false);

    auto compiles = [] { return doc::compile_cache_stats().at("compiles").get<long>(); };
    long before = compiles();
    for (int i = 0; i < 3; ++i) {
        const json rb = doc::doc_solve_mates(did, json(), -1).at("rebuild");
        CHECK(rb.at("complete") == false);
        CHECK_MESSAGE(rb.at("components")[0].at("error").get<std::string>().find("f2") !=
                      std::string::npos, rb.dump());
    }
    CHECK(compiles() == before);

    CHECK(doc::doc_rebuild(did).at("rebuild").at("complete") == false);
    CHECK(compiles() == before + 1);

    doc::doc_save(did, saved.string());
    before = compiles();
    const std::string again = doc::doc_open(saved.string()).at("doc_id").get<std::string>();
    if (again != did) cleanup.ids.push_back(again);
    CHECK(compiles() == before + 1);

    // The repaired part is a new document, so its failure is not remembered.
    doc::stepplus_save(part(4.0), path.string(), {});
    CHECK(doc::doc_solve_mates(did, json(), -1).at("rebuild").at("complete") == true);
}

// The daemon trims idle caches on a timer, whatever the documents are doing. Trimming
// while an assembly is open must leave it intact, and a later rebuild must still
// resolve its components (from the cache or by reloading them).
TEST_CASE("trimming idle caches keeps an open assembly whole and rebuildable") {
    const fs::path a = tmp("trim_a.step"), b = tmp("trim_b.step");
    const TwoComp assembly = two_component_assembly(a, b, "trim_idle_caches");
    doc::trim_idle_caches();
    json rebuilt = doc::doc_rebuild(assembly.doc_id);
    CHECK_FALSE(rebuilt.contains("code"));
    json tree = doc::doc_tree(assembly.doc_id);
    const json& body = tree.contains("tree") ? tree["tree"] : tree;
    REQUIRE(body["components"].size() == 2);
    CHECK(comp_transform(assembly.doc_id, assembly.cid_b).size() == 16);
    close_session_when_idle(assembly.doc_id);
    doc::trim_idle_caches();  // nothing open: every idle entry may go
    fs::remove(a);
    fs::remove(b);
}

TEST_CASE("nothing of a closed assembly stays once no document has been open for a while") {
    const json open = doc::doc_list();  // left by the cases above
    for (const json& row : open.at("docs"))
        close_session_when_idle(row.at("doc_id").get<std::string>());
    const fs::path part = tmp("idle_part.step");
    doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()}, part.string(), "step");
    // True when the part loads. Its file is unreadable below, so only a cache can have it.
    const auto inserts = [&](const auto& while_open) {
        const std::string did = doc::doc_new("assembly", "idle").at("doc_id").get<std::string>();
        bool ok = false;
        try {
            ok = doc::doc_apply_ops(did, -1, json::array({{{"op", "asm_insert_component"},
                                                           {"source", {{"path", part.string()}}}}}),
                                    false).at("rebuild").at("complete").get<bool>();
        } catch (const std::exception&) {}
        while_open();
        close_session_when_idle(did);
        return ok;
    };
    const auto nothing = [] {};
    CHECK(inserts([] { CHECK_FALSE(doc::trim_idle_caches(std::chrono::seconds(0))); }));
    const auto time = fs::last_write_time(part);
    const std::string blank(static_cast<std::size_t>(fs::file_size(part)), ' ');
    std::ofstream(part, std::ios::binary) << blank;
    fs::last_write_time(part, time);
    CHECK_FALSE(doc::trim_idle_caches());  // closed just now
    CHECK(inserts(nothing));
    CHECK(doc::trim_idle_caches(std::chrono::seconds(0)));
    CHECK_FALSE(inserts(nothing));
    fs::remove(part);
}

// Exploded views are display offsets on top of the solved poses: authoring them on a
// mate-driven component must neither be refused nor move it off the mate solution, the
// render path must show the offset while the agent toggle is on, and deleting the
// component drops its steps.
TEST_CASE("explode steps offset a mate-driven component without touching the solve") {
    fs::path pa = tmp("explode_a.step");
    fs::path pb = tmp("explode_b.step");
    TwoComp asm_ = two_component_assembly(pa, pb, "explode_step_test");
    json refs = json::array({
        {{"component", asm_.cid_a},
         {"selector", {{"kind", "face"}, {"centroid", json::array({5.0, 5.0, 10.0})}}}},
        {{"component", asm_.cid_b},
         {"selector", {{"kind", "face"}, {"centroid", json::array({45.0, 5.0, 10.0})}}}},
    });
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_add_mate"},
         {"mate", {{"type", "distance"}, {"value", {{"value", 30.0}, {"expr", nullptr}}},
                   {"align", "aligned"}, {"suppressed", false}, {"refs", refs}}}},
    }), false).contains("code"));
    const std::vector<double> solved = comp_transform(asm_.doc_id, asm_.cid_b);
    REQUIRE(solved.size() == 16);
    const auto min_z = [&](const json& world, const std::string& cid) {
        for (const json& b : world.at("bodies"))
            if (b.at("component") == cid) return b.at("bbox").at("min")[2].get<double>();
        return 1e300;
    };
    const double z0 = min_z(doc::doc_asm_world_bodies(asm_.doc_id, false, false), asm_.cid_b);

    // Bad input is refused by name and leaves the list alone.
    for (const json& bad : {
             json{{"op", "asm_explode_step"}, {"components", {"nope"}}, {"direction", "+z"},
                  {"distance", 5}},
             json{{"op", "asm_explode_step"}, {"components", {asm_.cid_b}},
                  {"direction", {0, 0, 0}}, {"distance", 5}},
             json{{"op", "asm_explode_step"}, {"components", {asm_.cid_b}}, {"direction", "+z"}},
             json{{"op", "asm_explode_step"}, {"components", {asm_.cid_b}}, {"direction", "+z"},
                  {"distance", 5}, {"stage", -1}},
             json{{"op", "asm_explode_step"}, {"components", {asm_.cid_b}}, {"direction", "+z"},
                  {"distance", 5}, {"stage", 0.5}}}) {
        CAPTURE(bad.dump());
        CHECK_THROWS_AS(doc::doc_apply_ops(asm_.doc_id, -1, json::array({bad}), false),
                        doc::OpError);
    }
    CHECK(doc::doc_tree(asm_.doc_id).at("tree").at("explode").empty());

    // Two steps on the mated component add up: 30 + 10 along +Z.
    const json resp = doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_explode_step"}, {"components", {asm_.cid_b}}, {"direction", {0, 0, 2}},
         {"distance", 30.0}},
        {{"op", "asm_explode_step"}, {"component", asm_.cid_b}, {"direction", "+z"},
         {"distance", 10.0}},
    }), false);
    REQUIRE(!resp.contains("code"));
    CHECK(resp.value("rebuild", json::object()).value("converged", false) == true);
    const json tree = doc::doc_tree(asm_.doc_id).at("tree");
    REQUIRE(tree.at("explode").size() == 2);
    CHECK(tree.at("explode")[0].at("vector") == json::array({0.0, 0.0, 1.0}));
    CHECK(tree.at("mates").size() == 1);
    // The solved pose is unchanged.
    const std::vector<double> after = comp_transform(asm_.doc_id, asm_.cid_b);
    REQUIRE(after.size() == 16);
    for (int i = 0; i < 16; ++i) CHECK(std::abs(after[i] - solved[i]) < 1e-6);

    // The agent render toggle reports the full vector and the render bodies move by it.
    const json on = doc::doc_set_render_explode(asm_.doc_id, true);
    CHECK(on.at("automatic") == false);
    REQUIRE(on.at("components").size() == 1);
    CHECK(on.at("components")[0].at("component") == asm_.cid_b);
    CHECK(on.at("components")[0].at("vector")[2].get<double>() == doctest::Approx(40.0));
    // The render frames the exploded layout while the toggle is on (the top of the lifted
    // cube rises 40 mm, the bottom stays, so the framing centre rises 20 mm) and the plain
    // layout once it is off.
    const fs::path png = tmp("explode_view.png");
    const auto frame_z = [&]() {
        const json r = doc::doc_render_view(asm_.doc_id, png.string(), "front", false);
        REQUIRE(r.value("ok", false));
        return r.at("frame").at("center")[2].get<double>();
    };
    const double exploded_z = frame_z();
    doc::doc_set_render_explode(asm_.doc_id, false);
    CHECK(exploded_z - frame_z() == doctest::Approx(20.0).epsilon(0.02));
    // The app-facing explode state stayed collapsed, so asm_world_bodies(explode) is home.
    CHECK(min_z(doc::doc_asm_world_bodies(asm_.doc_id, true, false), asm_.cid_b) ==
          doctest::Approx(z0));
    // With the app's explode on, the same offsets apply on top of the solved pose.
    doc::doc_set_explode_state(asm_.doc_id, true, 1.0);
    CHECK(min_z(doc::doc_asm_world_bodies(asm_.doc_id, true, false), asm_.cid_b) ==
          doctest::Approx(z0 + 40.0));
    doc::doc_set_explode_state(asm_.doc_id, false, 1.0);

    // Steps with a stage take turns: half way the first is done and the second not begun.
    const auto step = [&](double distance, int stage) {
        return json{{"component", asm_.cid_b}, {"vector", {0, 0, 1}}, {"distance", distance}, {"stage", stage}};
    };
    const auto set_steps = [&](const json& steps) {
        const json op{{"op", "asm_set_explode"}, {"steps", steps}};
        return doc::doc_apply_ops(asm_.doc_id, -1, json::array({op}), false);
    };
    REQUIRE(!set_steps(json::array({step(30.0, 0), step(10.0, 1)})).contains("code"));
    CHECK(doc::doc_set_explode_state(asm_.doc_id, true, 0.5).at("explode").at("stages") == 2);
    CHECK(min_z(doc::doc_asm_world_bodies(asm_.doc_id, true, false), asm_.cid_b) ==
          doctest::Approx(z0 + 30.0));
    doc::doc_set_explode_state(asm_.doc_id, false, 1.0);
    CHECK_THROWS(set_steps(json::array({step(5.0, 10000)})));
    CHECK(doc::doc_tree(asm_.doc_id).at("tree").at("explode").size() == 2);

    // asm_explode_auto replaces the steps with the automatic plan; deleting the component
    // (and its mate) drops its steps.
    try {
        doc::doc_apply_ops(asm_.doc_id, -1, json::array({
            {{"op", "asm_explode_auto"}, {"scale", 2.0}}}), false);
        const json steps = doc::doc_tree(asm_.doc_id).at("tree").at("explode");
        CHECK_FALSE(steps.empty());
        for (const json& s : steps) CHECK(s.at("distance").get<double>() > 0.0);
    } catch (const doc::OpError& e) {
        // Refused only when the automatic plan moves nothing; it must say so.
        CHECK(std::string(e.what()).find("nothing to explode") != std::string::npos);
    }
    REQUIRE(!doc::doc_apply_ops(asm_.doc_id, -1, json::array({
        {{"op", "asm_explode_step"}, {"components", {asm_.cid_b}}, {"direction", "+z"},
         {"distance", 5.0}},
        {{"op", "asm_delete_component"}, {"id", asm_.cid_b}, {"cascade", true}},
    }), false).contains("code"));
    for (const json& s : doc::doc_tree(asm_.doc_id).at("tree").at("explode"))
        CHECK(s.at("component") != asm_.cid_b);
    fs::remove(png);
    fs::remove(pa);
    fs::remove(pb);
}

TEST_CASE("non-native component fingerprints match by content, not by mtime") {
    // A clone on another machine or OS gives every file a new mtime (and MSVC counts
    // file_clock ticks from another epoch), so a STEP/BREP source is matched by its bytes.
    const fs::path part = tmp("fingerprint_content_part.brep");
    struct Cleanup {
        fs::path part;
        ~Cleanup() { std::error_code ec; fs::remove(part, ec); }
    } cleanup{part};
    doc::export_bodies({BRepPrimAPI_MakeBox(10.0, 10.0, 10.0).Shape()}, part.string(), "brep");
    const json root{{"schema", "aicad.asm/1"}, {"components", json::array({
        {{"id", "a"}, {"fixed", true}, {"source", {{"path", part.string()}}}}})}};
    json saved = doc::asm_component_fingerprints(root, {});
    REQUIRE(saved.size() == 1);
    REQUIRE(saved[0].contains("sha256"));
    CHECK(saved[0].at("sha256").get<std::string>().size() == 64);

    saved[0]["mtime"] = saved[0].at("mtime").get<long long>() + 1234567;  // a fresh clone
    CHECK(doc::asm_fingerprints_match(root, {}, saved));

    json legacy = saved;  // saved before content hashes: the stamp still decides
    legacy[0].erase("sha256");
    CHECK_FALSE(doc::asm_fingerprints_match(root, {}, legacy));

    json other = saved;
    other[0]["sha256"] = std::string(64, '0');
    CHECK_FALSE(doc::asm_fingerprints_match(root, {}, other));
}
