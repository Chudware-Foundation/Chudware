#include "document_test_helpers.h"
#include <doctest/doctest.h>
#include "doc/byte_budget.h"
#include "doc/assembly.h"
#include "doc/document.h"
#include "doc/picks.h"
#include "doc/session.h"
#include "doc/session_internal.h"
#include "doc/build_watch.h"
#include "doc/mesh_ahead.h"
#include "doc/stepplus.h"
#include "geom/booleans.h"
#include "util/aicm_handoff.h"
#include "util/hardware_fault.h"
#include "util/thread_pool.h"

#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepTools.hxx>
#include <GeomConvert.hxx>
#include <Geom_BSplineCurve.hxx>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace document_test;

// C2/C3/C4. FAILED-BATCH UNDO CORRUPTION (session_rebuild.cpp apply_ops_locked). A batch that
//     passes structural validation but FAILS to compile (r.ok==false) used to be committed
//     anyway: it pushed a ghost revision onto the undo stack and persisted the errored
//     feature in the tree, so undo/redo then stepped through phantom states. The fix
//     snapshots the pre-batch session state and, on a rejected compile, restores doc +
//     revision + both undo/redo stacks, then RETURNS an in-band rejection (per-feature
//     ok:false at rc 0, the batch-atomicity contract — it does NOT throw) — leaving the
//     session EXACTLY as before. Here: a successful box, then a fillet on a round-edge query
//     that matches no edges on a box (compiles to r.ok==false). The failed batch must be a
//     no-op on the live session, and a single undo must revert the LAST SUCCESSFUL feature
//     (the box), not a ghost.
TEST_CASE("C2/C3/C4: a compile-rejected batch leaves the doc and undo stacks untouched") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_undo;
    using chudware::doc::doc_tree;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };
    bool with_tess = true;
    SUBCASE("display response") {}
    SUBCASE("mesh response opt-out") { with_tess = false; }

    json nr = doc_new("part", "FailBatchUndo");
    const std::string id = nr.at("doc_id").get<std::string>();

    // (1) A successful feature: revision advances, the box is in the tree.
    json okops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(40)}, {"width", dimv(30)}, {"height", dimv(20)}}}}}},
    });
    json okresp = doc_apply_ops(id, -1, okops, false);
    const long rev_after_box = okresp.at("revision").get<long>();
    json tree_after_box = doc_tree(id).at("tree");
    REQUIRE(tree_after_box.at("features").size() == 1);

    // (2) A batch that validates but fails to compile: fillet a ROUND edge of a box (none).
    //     doc_apply_ops RETURNS an in-band rejection (rc 0, no throw — the batch-atomicity
    //     contract): the failing feature's status is ok:false, and the session is left as it
    //     was (steps 3+4 verify no ghost revision / clean undo).
    json badops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "BadFillet"},
             {"params", {{"radius", dimv(3)}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}},
    });
    json badresp;
    CHECK_NOTHROW(badresp = doc_apply_ops(id, -1, badops, false, with_tess));
    CHECK(badresp.contains("tess") == with_tess);
    bool any_failed = false;
    for (const json& st : badresp.at("rebuild").at("feature_status"))
        if (!st.value("ok", true)) any_failed = true;
    CHECK(any_failed);  // rejected batch -> in-band {feature_status ok:false} (so agents see it)

    // (3) The failed batch was a NO-OP: same revision, same tree (no ghost, no errored
    //     feature persisted). doc_tree does not bump the revision, so it reads the live one.
    json after_fail = doc_tree(id);
    CHECK(after_fail.at("revision").get<long>() == rev_after_box);
    REQUIRE(after_fail.at("tree").at("features").size() == 1);  // ONLY the box, no BadFillet
    CHECK(after_fail.at("tree").at("features")[0].at("name").get<std::string>() == "Blk");

    // (4) A single undo cleanly reverts the LAST SUCCESSFUL feature (the box) — not a ghost
    //     revision left by the rejected batch — so the part returns to empty.
    json undone = doc_undo(id);
    CHECK(undone.at("tree").at("features").size() == 0);
}

TEST_CASE("large snapshots share unchanged bytes and survive arbitrary predecessor removal") {
    using namespace chudware::doc;
    const std::string text = std::string(8192, 'a') + "δ" + std::string(8192, 'z');
    std::vector<std::string> expected{text, text, "β" + text, text + "Ω",
                                      text.substr(20), text.substr(0, text.size() - 13),
                                      text.substr(0, 8192) + "μ" + text.substr(8194)};
    std::vector<JsonSnapshot> stack;
    for (const auto& value : expected) {
        stack.push_back(JsonSnapshot(value, stack.empty() ? nullptr : &stack.back()));
        std::ostringstream out;
        stack.back().write(out);
        CHECK(out.str() == value);
        CHECK(stack.back().size() == value.size());
    }
    const auto identity = [](const JsonSnapshot& s) -> const JsonSnapshot& { return s; };
    // Every entry is reconstructible even if we discard the full initial edit.
    stack.erase(stack.begin());
    for (std::size_t i = 0; i < stack.size(); ++i) CHECK(stack[i].text() == expected[i + 1]);
    const auto bytes = stack.back().resident_bytes(nullptr);
    CHECK(snapshot_overflow(stack, bytes + 1024, identity) == 0);
    CHECK(snapshot_overflow(stack, bytes - 1, identity) == stack.size());
    stack.push_back(JsonSnapshot(std::string(8192, 'b'), &stack.back()));
    CHECK(snapshot_overflow(stack, stack.back().resident_bytes(nullptr), identity) == stack.size() - 1);
    stack.push_back(JsonSnapshot("small", &stack.back()));
    CHECK(stack.back().text() == "small");
    CHECK(stack.back().resident_bytes(nullptr) < 1024);
}

TEST_CASE("undo, redo and cancel snapshots of one document share its text") {
    using namespace chudware::doc;
    const auto id = doc_new("part", "shared history").at("doc_id").get<std::string>();
    // A long expression makes the document larger than the blocks that are shared.
    doc_apply_ops(id, 0, json::array({{{"op", "add_feature"}, {"feature", {{"type", "box"},
        {"name", std::string(200000, 'n')}, {"refs", json::object()},
        {"params", {{"length", 1}, {"width", 1}, {"height", 1}}}}}}}), false);
    const auto edit = [&](int length) {
        doc_apply_ops(id, -1, json::array({{{"op", "edit_feature"}, {"id", "f1"},
                                           {"params", {{"length", length}}}}}), false);
    };
    const auto session = session_detail::pin_session(id);
    REQUIRE(session);
    edit(2);
    CHECK(session->undo_stack.back().snapshot.resident_bytes(nullptr) > 200000);
    doc_checkpoint(id);
    CHECK(session->checkpoints.rbegin()->second.resident_bytes(&session->undo_stack.back().snapshot) < 4096);
    edit(3);
    doc_undo(id);
    REQUIRE(session->redo_stack.size() == 1);
    CHECK(session->redo_stack[0].snapshot.resident_bytes(&session->undo_stack.back().snapshot) < 4096);
    const auto two = doc_undo(id);
    CHECK(two.at("tree").at("features")[0].at("params").at("length") == 1);
    doc_redo(id);
    CHECK(doc_redo(id).at("tree").at("features")[0].at("params").at("length") == 3);
    CHECK(doc_undo(id).at("tree").at("features")[0].at("params").at("length") == 2);
    doc_close(id);
}

TEST_CASE("study edits retain 100 undo steps and independent cancel checkpoints") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "SharedHistory").at("doc_id");
    const auto study = [](int load) {
        return json{{"id", "one"}, {"name", "Example"}, {"force", load},
                    {"notes", std::string(9200, 'x')}};
    };
    doc_sim_study_add(id, study(0));
    doc_clear_history(id);
    std::vector<std::string> checkpoints;
    for (int i = 1; i <= 103; ++i) {
        doc_sim_study_edit(id, "one", study(i));
        if (i <= 34) checkpoints.push_back(doc_checkpoint(id).at("checkpoint"));
    }
    const auto current = [&]() { return doc_sim_study_list(id).at("studies").at(0); };
    for (int i = 102; i >= 3; --i) {
        doc_undo(id);
        REQUIRE(current() == study(i));
    }
    CHECK_THROWS_AS(doc_undo(id), OpError);
    for (int i = 4; i <= 103; ++i) {
        doc_redo(id);
        REQUIRE(current() == study(i));
    }
    doc_clear_history(id);
    CHECK_THROWS_AS(doc_revert(id, checkpoints[1]), OpError);
    doc_revert(id, checkpoints[2]);
    CHECK(current() == study(3));
    doc_revert(id, checkpoints.back());
    CHECK(current() == study(34));
    doc_undo(id);
    CHECK(current() == study(3));
    doc_close(id);
}

TEST_CASE("doc_revert revision guard restores only the expected committed state") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "GuardedRevert").at("doc_id");
    const json ops = json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10}, {"width", 10}, {"height", 10}}}}}}
    });
    const json checkpoint = doc_checkpoint(id);
    REQUIRE(checkpoint.at("revision") == 0);
    const json applied = doc_apply_ops(id, -1, ops, false);
    REQUIRE(applied.at("revision") == 1);
    const json restored = doc_revert(id, checkpoint.at("checkpoint"), 1);
    CHECK(restored.at("tree").at("features").empty());
    CHECK(restored.at("revision") == 2);

    const json stale_checkpoint = doc_checkpoint(id);
    REQUIRE(stale_checkpoint.at("revision") == 2);
    const json committed = doc_apply_ops(id, -1, ops, false);
    const json before = doc_tree(id);
    REQUIRE(before.at("revision") == committed.at("revision"));
    try {
        doc_revert(id, stale_checkpoint.at("checkpoint"), stale_checkpoint.at("revision").get<long>());
        FAIL("stale revert must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "stale_revision");
        CHECK(error.detail.at("current_revision") == before.at("revision"));
        CHECK(std::string(error.what()) == "expect_revision 2 != current 3");
    }
    const json after = doc_tree(id);
    CHECK(after.at("tree") == before.at("tree"));
    CHECK(after.at("revision") == before.at("revision"));
    CHECK_THROWS_WITH(doc_revert(id, stale_checkpoint.at("checkpoint")),
                      ("no such checkpoint '" + stale_checkpoint.at("checkpoint").get<std::string>() + "'").c_str());
    doc_close(id);
}

TEST_CASE("stale push-pull leaves peer edit and undo history intact") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "GuardedPushPull").at("doc_id");
    auto box = [](const char* name, double x) {
        return json::array({{{"op", "add_feature"}, {"feature",
            {{"type", "box"}, {"name", name},
             {"params", {{"length", 10}, {"width", 10}, {"height", 10},
                         {"at", {x, 0, 0}}}}}}}});
    };
    const json first = doc_apply_ops(id, -1, box("First", 0), false);
    const json saved = doc_checkpoint(id);
    const json restored = doc_revert(id, saved.at("checkpoint"), first.at("revision"));
    const json peer = doc_apply_ops(id, -1, box("Peer", 30), false);
    const json before = doc_tree(id);
    for (double distance : {0.0, 2.0}) {
        try {
            doc_push_pull(id, 1, 1, distance, true, restored.at("revision"));
            FAIL("stale push-pull must throw");
        } catch (const OpError& error) {
            CHECK(error.code == "stale_revision");
            CHECK(error.detail.at("current_revision") == peer.at("revision"));
        }
        CHECK(doc_tree(id).at("tree") == before.at("tree"));
        CHECK(doc_tree(id).at("revision") == before.at("revision"));
    }
    const json undone = doc_undo(id);
    CHECK(undone.at("tree").at("features").size() == 1);
    CHECK(undone.at("tree").at("features")[0].at("name") == "First");
    doc_close(id);
}

TEST_CASE("doc_apply_ops mesh response opt-out preserves edits and subsequent display") {
    using namespace chudware::doc;
    const std::string id = doc_new("part", "NoTessEdit").at("doc_id");
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 30.0},
                        {"centered", false}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    const json edited = doc_apply_ops(id, built.at("revision").get<long>(), json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 25.0}}}}
    }), false, false);
    CHECK_FALSE(edited.contains("tess"));
    CHECK(edited.at("volume").get<double>() == doctest::Approx(15000.0));
    REQUIRE(edited.at("rebuild").at("feature_status").size() == 1);
    CHECK(edited.at("rebuild").at("feature_status")[0].at("ok").get<bool>());
    CHECK(edited.at("tree").at("features")[0].at("params").at("length") == 25.0);
    CHECK(edited.at("owner_map") == built.at("owner_map"));

    const json copied = doc_apply_ops(id, -1, json::array({
        {{"op", "copy_feature"}, {"id", feature}}
    }), false, false);
    CHECK_FALSE(copied.contains("tess"));
    CHECK(copied.at("revision") == edited.at("revision"));
    CHECK(copied.at("id_map").at("$bundle").at("features").at("$0")
              .at("params").at("length") == 25.0);
    CHECK(copied.at("rebuild").at("feature_status")[0].at("ok").get<bool>());

    // Activation must display the new geometry, not an old pre-opt-out mesh.
    const json displayed = doc_activate(id);
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(displayed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(25.0));
    CHECK(hi[1] - lo[1] == doctest::Approx(20.0));
    CHECK(hi[2] - lo[2] == doctest::Approx(30.0));
    CHECK(displayed.at("revision") == edited.at("revision"));
    CHECK(doc_undo(id).at("volume").get<double>() == doctest::Approx(6000.0));
    CHECK(doc_redo(id).at("volume").get<double>() == doctest::Approx(15000.0));
}

TEST_CASE("read-only copy from failed history preserves repair and undo") {
    using namespace chudware::doc;
    const std::string source = doc_new("part", "CopyFailedHistory").at("doc_id");
    struct Cleanup {
        std::string id;
        std::string target;
        std::filesystem::path file;
        ~Cleanup() {
            if (!target.empty()) doc_close(target);
            if (!id.empty()) doc_close(id);
            std::error_code error;
            std::filesystem::remove(file, error);
        }
    } cleanup{source, {}, std::filesystem::temp_directory_path() / (source + "-copy.step+")};
    const auto dirty = [](const std::string& id) -> json {
        const json docs = doc_list();
        for (const auto& entry : docs.at("docs"))
            if (entry.at("doc_id") == id) return entry.at("dirty");
        return nullptr;
    };
    const json built = doc_apply_ops(source, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"},
            {"params", {{"length", 10.0}, {"width", 20.0}, {"height", 30.0}}}}}}
    }), false, false);
    const std::string feature = built.at("id_map").at("$0");
    json historical = built.at("tree");
    historical["features"].push_back({{"id", "broken"}, {"type", "unsupported_feature"},
        {"params", json::object()}, {"refs", json::object()}});
    stepplus_save(historical, cleanup.file.string(), {});
    doc_close(source);
    cleanup.id.clear();
    const json opened = doc_open(cleanup.file.string());
    cleanup.id = opened.at("doc_id");
    REQUIRE(opened.at("rebuild").at("feature_status").size() == 2);
    CHECK(opened.at("rebuild").at("feature_status")[0].at("id") == feature);
    CHECK(opened.at("rebuild").at("feature_status")[0].at("ok") == true);
    REQUIRE_FALSE(opened.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    CHECK(opened.at("geometry_state") == "incomplete");
    CHECK(opened.at("cache_trust") == "unverified");
    const json before = doc_tree(cleanup.id);
    REQUIRE(dirty(cleanup.id) == false);
    const json copy_ops = json::array({{{"op", "copy_feature"}, {"id", feature}}});
    const json copied = doc_apply_ops(cleanup.id, before.at("revision"), copy_ops, false, false);
    const json& bundle = copied.at("id_map").at("$bundle");
    CHECK(bundle.at("kind") == "aicad.feature_bundle/1");
    CHECK(bundle.at("root") == "$0");
    CHECK(bundle.at("feature_order") == json::array({"$0"}));
    CHECK(bundle.at("source_ids").at("$0") == feature);
    CHECK(bundle.at("features").at("$0").at("type") == "box");
    CHECK_FALSE(bundle.at("features").at("$0").contains("id"));
    CHECK(bundle.at("features").at("$0").at("params") ==
          before.at("tree").at("features")[0].at("params"));
    CHECK(copied.at("id_map").at("$bundle:0") == bundle);
    CHECK_FALSE((copied.contains("rejected_tree") && !copied.at("rejected_tree").is_null()));
    CHECK_FALSE(copied.contains("tess"));
    CHECK(copied.at("rebuild").at("ok") == false);
    CHECK(copied.at("rebuild").at("feature_status") == opened.at("rebuild").at("feature_status"));
    CHECK(copied.at("geometry_state") == "incomplete");
    CHECK(copied.at("cache_trust") == "unverified");
    CHECK(copied.at("revision") == before.at("revision"));
    CHECK(copied.at("tree") == before.at("tree"));
    CHECK(doc_tree(cleanup.id) == before);
    CHECK(dirty(cleanup.id) == false);
    CHECK_THROWS_AS(doc_undo(cleanup.id), OpError);

    // A failed live history does not certify the partial box as current geometry.
    // The bundle is usable independently of the unsolvable source history.
    cleanup.target = doc_new("part", "CopiedFeatureTarget").at("doc_id");
    const json pasted = doc_apply_ops(cleanup.target, -1, json::array({
        {{"op", "paste_feature"}, {"bundle", bundle}}
    }), false, false);
    REQUIRE(pasted.at("rebuild").at("ok").get<bool>());
    CHECK(pasted.at("geometry_state") == "current");
    CHECK(pasted.at("volume").get<double>() == doctest::Approx(6000.0));

    // Cached failure diagnostics describe the existing history, not rejection
    // of this copy, including in the native dry-run consumer.
    const json predicted = doc_dry_run_ops(cleanup.id, copy_ops);
    CHECK(predicted.at("ok") == true);
    CHECK(predicted.at("source_revision") == before.at("revision"));
    CHECK(predicted.at("rebuild").at("ok") == false);
    CHECK(predicted.at("rebuild").at("feature_status") == copied.at("rebuild").at("feature_status"));
    const json invalid_ops = json::array({{{"op", "copy_feature"}, {"id", "missing"}}});
    CHECK(doc_dry_run_ops(cleanup.id, invalid_ops).at("ok") == false);
    CHECK_THROWS_AS(doc_apply_ops(cleanup.id, -1, invalid_ops, false, false), OpError);
    const json partially_invalid = json::array({
        {{"op", "copy_feature"}, {"id", feature}},
        {{"op", "copy_feature"}, {"id", "missing"}}
    });
    CHECK_THROWS_AS(doc_apply_ops(cleanup.id, before.at("revision"), partially_invalid, false, false),
                    OpError);
    CHECK(doc_tree(cleanup.id) == before);
    CHECK(dirty(cleanup.id) == false);
    CHECK_THROWS_AS(doc_undo(cleanup.id), OpError);
    const json repaired = doc_apply_ops(cleanup.id, before.at("revision"), json::array({
        {{"op", "delete_feature"}, {"id", "broken"}},
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 25.0}}}}
    }), false, false);
    REQUIRE(repaired.at("rebuild").at("ok").get<bool>());
    CHECK_FALSE(repaired.contains("rejected_tree"));
    CHECK(repaired.at("revision").get<long>() == before.at("revision").get<long>() + 1);
    CHECK(repaired.at("geometry_state") == "current");
    REQUIRE(repaired.at("tree").at("features").size() == 1);
    CHECK(repaired.at("tree").at("features")[0].at("id") == feature);
    CHECK(repaired.at("tree").at("features")[0].at("params").at("length") == 25.0);
    CHECK(repaired.at("volume").get<double>() == doctest::Approx(15000.0));
    CHECK(dirty(cleanup.id) == true);
    const json repaired_tree = doc_tree(cleanup.id);
    try {
        doc_apply_ops(cleanup.id, before.at("revision"), copy_ops, false, false);
        FAIL("stale read-only copy must throw");
    } catch (const OpError& error) {
        CHECK(error.code == "stale_revision");
    }
    CHECK(doc_tree(cleanup.id) == repaired_tree);
    const json repaired_copy = doc_apply_ops(cleanup.id, repaired.at("revision"), copy_ops, false, false);
    CHECK(repaired_copy.at("revision") == repaired.at("revision"));
    CHECK(repaired_copy.at("tree") == repaired.at("tree"));
    CHECK(repaired_copy.at("rebuild").at("ok") == true);

    // A genuinely rejected candidate remains a dry-run failure, with no ghost
    // undo entry ahead of the repair.
    const json bad_candidate = doc_dry_run_ops(cleanup.id, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"},
            {"params", {{"radius", 3.0}}},
            {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}}
    }));
    CHECK(bad_candidate.at("ok") == false);
    CHECK_FALSE(bad_candidate.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    CHECK(doc_tree(cleanup.id) == repaired_tree);

    const json undone = doc_undo(cleanup.id);
    CHECK(undone.at("revision").get<long>() == repaired.at("revision").get<long>() + 1);
    CHECK(undone.at("tree") == before.at("tree"));
    CHECK(undone.at("rebuild").at("ok") == false);
    CHECK(undone.at("rebuild").at("feature_status").back().at("id") == "broken");
    CHECK(undone.at("rebuild").at("feature_status").back().at("ok") == false);
    // This is the repaired display retained as stale, not current geometry for
    // the restored failed history; its volume is not an undo oracle.
    CHECK(undone.at("geometry_state") == "last_good");
    CHECK(undone.at("cache_trust") == "unverified");
    CHECK_THROWS_AS(doc_undo(cleanup.id), OpError);
    const json copied_after_undo = doc_apply_ops(cleanup.id, undone.at("revision"), copy_ops, false, false);
    CHECK(copied_after_undo.at("id_map").at("$bundle") == bundle);
    CHECK(copied_after_undo.at("revision") == undone.at("revision"));
    CHECK(copied_after_undo.at("tree") == before.at("tree"));
    CHECK(copied_after_undo.at("rebuild").at("ok") == false);
    CHECK(copied_after_undo.at("geometry_state") == "last_good");
    CHECK_FALSE((copied_after_undo.contains("rejected_tree") &&
                 !copied_after_undo.at("rejected_tree").is_null()));
    const json redone = doc_redo(cleanup.id);
    CHECK(redone.at("revision").get<long>() == undone.at("revision").get<long>() + 1);
    CHECK(redone.at("tree") == repaired.at("tree"));
    CHECK(redone.at("rebuild").at("ok") == true);
    CHECK(redone.at("geometry_state") == "current");
}

TEST_CASE("editing a part with a failed feature rebuilds only from the failure on") {
    using namespace chudware::doc;
    json tree = doc_tree(doc_new("part", "FailedTail").at("doc_id")).at("tree");
    doc_close(tree.at("id"));
    for (int i = 0; i < 4; ++i)
        tree["features"].push_back({{"id", "f" + std::to_string(i + 1)},
            {"name", "Box" + std::to_string(i + 1)}, {"suppressed", false}, {"type", "box"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0},
                        {"at", json::array({20.0 * i, 0.0, 0.0})}}}, {"refs", json::object()}});
    tree["features"].push_back({{"id", "f5"}, {"name", "Broken"}, {"suppressed", false},
        {"type", "fillet"},
        {"params", {{"radius", 1.0}}},
        {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}});
    struct Cleanup {
        std::filesystem::path file;
        std::string id;
        ~Cleanup() {
            if (!id.empty()) doc_close(id);
            std::error_code error;
            std::filesystem::remove(file, error);
        }
    } cleanup{std::filesystem::temp_directory_path() / "chudware-failed-tail.step+", {}};
    stepplus_save(tree, cleanup.file.string(), {});
    const json opened = doc_open(cleanup.file.string());
    cleanup.id = opened.at("doc_id");
    REQUIRE(opened.at("rebuild").at("ok") == false);
    CHECK(opened.at("rebuild").at("doc_status").at("features_reused") == 0);

    const auto edit = [&](const json& op) {
        return doc_apply_ops(cleanup.id, -1, json::array({op}), false, false);
    };
    // Still broken: the four boxes before the failure are not built again.
    const json rejected = edit({{"op", "add_feature"}, {"feature", {{"type", "box"},
        {"params", {{"length", 5.0}, {"width", 5.0}, {"height", 5.0}}}}}});
    CHECK(rejected.at("rebuild").at("ok") == false);
    CHECK(rejected.at("cache_trust") == "unverified");
    CHECK(rejected.at("rebuild").at("doc_status").at("features_reused") == 4);
    CHECK_THROWS_AS(doc_save(cleanup.id, cleanup.file.string()), OpError);

    const json repaired = edit({{"op", "delete_feature"}, {"id", "f5"}});
    CHECK(repaired.at("rebuild").at("ok") == true);
    CHECK(repaired.at("cache_trust") == "verified");
    CHECK(repaired.at("rebuild").at("doc_status").at("features_reused") == 4);
    CHECK(repaired.at("volume").get<double>() == doctest::Approx(4000.0));
}

TEST_CASE("doc_apply_ops mesh response opt-out preserves assembly poses and diagnostics") {
    using namespace chudware::doc;
    const std::string id = doc_new("assembly", "NoTessAssembly").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / id;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto source = dir / "block.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(10, 20, 30).Shape(), source.string().c_str()));
    const json built = doc_apply_ops(id, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", source.string()}}}, {"fixed", true}}
    }), false);
    const std::string component = built.at("id_map").at("$0");
    const json moved = doc_apply_ops(id, built.at("revision").get<long>(), json::array({
        {{"op", "asm_edit_component"}, {"id", component}, {"source", source.string()},
         {"transform", {1,0,0,40, 0,1,0,50, 0,0,1,60, 0,0,0,1}}}
    }), false, false);
    CHECK_FALSE(moved.contains("tess"));
    REQUIRE(moved.at("rebuild").at("components").size() == 1);
    CHECK(moved.at("rebuild").at("components")[0].at("ok").get<bool>());
    CHECK(moved.at("rebuild").at("converged").get<bool>());
    CHECK(moved.at("rebuild").at("dof") == 0);
    CHECK(moved.at("rebuild").at("mates") == json::array());
    CHECK(moved.at("owner_map") == built.at("owner_map"));
    CHECK(moved.contains("pose_transport"));
    CHECK(moved.at("tree").at("components")[0].at("transform")[3] == 40);

    // A later default doc_apply_ops call must still publish the moved assembly.
    const json displayed = doc_apply_ops(id, -1, json::array(), false);
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(displayed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(lo[0] == doctest::Approx(40.0));
    CHECK(lo[1] == doctest::Approx(50.0));
    CHECK(lo[2] == doctest::Approx(60.0));
    CHECK(hi[0] == doctest::Approx(50.0));
    CHECK(hi[1] == doctest::Approx(70.0));
    CHECK(hi[2] == doctest::Approx(90.0));

    // Copying an assembly feature must reuse the current solve rather than
    // re-solving and silently rewriting component poses.
    const json patterned = doc_apply_ops(id, displayed.at("revision"), json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "asm_linear_pattern"},
            {"refs", {{"components", json::array({component})}, {"dir1", "axis.x"}}},
            {"params", {{"count1", 2}, {"spacing1", 20.0}}}}}}
    }), false, false);
    const std::string pattern = patterned.at("id_map").at("$0");
    REQUIRE(patterned.at("rebuild").at("feature_status").back().at("ok").get<bool>());
    doc_clear_history(id);
    const json before_copy = doc_tree(id);
    const json copied = doc_apply_ops(id, before_copy.at("revision"), json::array({
        {{"op", "copy_feature"}, {"id", pattern}}
    }), false, false);
    CHECK(copied.at("id_map").at("$bundle").at("features").at("$0").at("type") ==
          "asm_linear_pattern");
    CHECK(copied.at("revision") == before_copy.at("revision"));
    CHECK(copied.at("tree") == before_copy.at("tree"));
    CHECK(copied.at("rebuild").at("feature_status") == patterned.at("rebuild").at("feature_status"));
    CHECK(doc_tree(id) == before_copy);
    CHECK_THROWS_AS(doc_undo(id), OpError);
    CHECK(doc_close(id));
}

TEST_CASE("unsaved part edits push current geometry to direct and nested assemblies") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "LiveSource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (part + "-live-assembly");
    std::filesystem::create_directories(dir);
    std::vector<std::string> documents{part};
    const auto close_when_idle = [](const std::string& id) {
        for (int attempt = 0; attempt < 3000; ++attempt) {
            try { return doc_close(id); }
            catch (const OpError& e) {
                if (e.code != "doc_busy") throw;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        return false;
    };
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& documents;
        const decltype(close_when_idle)& close;
        ~Cleanup() {
            set_cache_refresh_sink({});
            for (auto it = documents.rbegin(); it != documents.rend(); ++it)
                try { close(*it); } catch (...) {}
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, documents, close_when_idle};
    const json box = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    const std::string feature = box.at("id_map").at("$0");
    const auto part_path = dir / "source.step+";
    doc_save(part, part_path.string());
    const auto saved_stamp = std::filesystem::last_write_time(part_path);
    const std::string assembly = doc_new("assembly", "LiveAssembly", false, dir.string()).at("doc_id");
    documents.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "./source.step+"}}}, {"fixed", true},
         {"transform", {1,0,0,40, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
    }), false);
    const auto assembly_path = dir / "assembly.step+";
    doc_save(assembly, assembly_path.string());
    std::string displayed = assembly;
    std::filesystem::path displayed_path = assembly_path;
    SUBCASE("direct component") {}
    SUBCASE("component inside a saved subassembly") {
        displayed = doc_new("assembly", "LiveRoot", false, dir.string()).at("doc_id");
        documents.push_back(displayed);
        doc_apply_ops(displayed, -1, json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", "./assembly.step+"}}}, {"fixed", true}}
        }), false);
        displayed_path = dir / "root.step+";
        doc_save(displayed, displayed_path.string());
    }
    const long initial_revision = doc_tree(displayed).at("revision");
    const json checkpoint = doc_checkpoint(part);
    struct Pushes {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<json> events;
    };
    const auto pushes = std::make_shared<Pushes>();
    set_cache_refresh_sink([pushes, displayed](const std::string& id, const json& response) {
        if (id != displayed) return;
        // Notifications must run outside document locks: consumers can fetch the tree.
        json event = response;
        event["_tree_revision_in_callback"] = doc_tree(id).at("revision");
        {
            std::lock_guard<std::mutex> lock(pushes->mutex);
            pushes->events.push_back(std::move(event));
        }
        pushes->changed.notify_all();
    });
    auto wait_push = [pushes](std::size_t n) -> json {
        std::unique_lock<std::mutex> lock(pushes->mutex);
        if (!pushes->changed.wait_for(lock, std::chrono::seconds(30),
                                      [&] { return pushes->events.size() >= n; }))
            return json();
        return pushes->events[n - 1];
    };
    auto push_count = [pushes]() {
        std::lock_guard<std::mutex> lock(pushes->mutex);
        return pushes->events.size();
    };
    auto check_mesh = [&](const json& response, double length) {
        render::DocMesh mesh;
        std::string error;
        REQUIRE_MESSAGE(render::loadAicmFile(response.at("tess").at("aicm_path"), mesh, error), error);
        REQUIRE(mesh.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(mesh.bodies[0], lo, hi);
        CHECK(hi[0] - lo[0] == doctest::Approx(length));
        CHECK((lo[0] + hi[0]) * 0.5 == doctest::Approx(40.0));
        CHECK(hi[1] - lo[1] == doctest::Approx(10.0));
        CHECK(hi[2] - lo[2] == doctest::Approx(10.0));
    };
    // No assembly call or source save may be needed to produce this snapshot.
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 20.0}}}}
    }), false, false);
    json pushed = wait_push(1);
    REQUIRE(pushed.is_object());
    CHECK(pushed.at("revision") == initial_revision + 1);
    CHECK(pushed.at("_tree_revision_in_callback") == pushed.at("revision"));
    check_mesh(pushed, 20.0);
    CHECK(std::filesystem::last_write_time(part_path) == saved_stamp);
    CHECK(stepplus_read_document(part_path.string()).at("features")[0].at("params").at("length") == 10.0);
    CHECK(doc_activate(displayed).at("revision") == initial_revision + 1);
    CHECK(push_count() == 1);

    doc_undo(part);
    pushed = wait_push(2);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 10.0);
    doc_redo(part);
    pushed = wait_push(3);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 20.0);
    doc_revert(part, checkpoint.at("checkpoint"));
    pushed = wait_push(4);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 10.0);
    doc_apply_ops(part, -1, json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 30.0}}}}
    }), false);
    pushed = wait_push(5);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 30.0);
    doc_save(displayed, displayed_path.string());
    CHECK(doc_close(part));
    pushed = wait_push(6);
    REQUIRE(pushed.is_object());
    check_mesh(pushed, 10.0);
    // Saving an assembly must not certify unsaved source geometry as a disk cache.
    set_cache_refresh_sink({});
    for (auto it = documents.rbegin(); it != documents.rend(); ++it) close_when_idle(*it);
    const json reopened = doc_open(displayed_path.string());
    documents.push_back(reopened.at("doc_id"));
    check_mesh(doc_activate(reopened.at("doc_id")), 10.0);
}

TEST_CASE("a rolled-back part preview does not rebuild dependent assemblies") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "PreviewSource").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (part + "-preview-assembly");
    std::filesystem::create_directories(dir);
    std::vector<std::string> documents{part};
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string>& documents;
        ~Cleanup() {
            set_cache_refresh_sink({});
            for (auto it = documents.rbegin(); it != documents.rend(); ++it)
                for (int attempt = 0; attempt < 3000; ++attempt) {
                    try { doc_close(*it); break; }
                    catch (const OpError& e) {
                        if (e.code != "doc_busy") break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, documents};
    const json built = doc_apply_ops(part, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Later"},
            {"params", {{"length", 2.0}, {"width", 2.0}, {"height", 2.0},
                        {"at", {0.0, 0.0, 10.0}}}}}}}
    }), false);
    const std::string feature = built.at("id_map").at("$0");
    const auto part_path = dir / "source.step+";
    doc_save(part, part_path.string());
    const std::string assembly = doc_new("assembly", "PreviewAssembly", false, dir.string()).at("doc_id");
    documents.push_back(assembly);
    doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", "./source.step+"}}}, {"fixed", true}}
    }), false);
    doc_activate(assembly);
    struct Pushes {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<json> events;
    };
    const auto pushes = std::make_shared<Pushes>();
    set_cache_refresh_sink([pushes, assembly](const std::string& id, const json& response) {
        if (id != assembly) return;
        {
            std::lock_guard<std::mutex> lock(pushes->mutex);
            pushes->events.push_back(response);
        }
        pushes->changed.notify_all();
    });
    auto wait_push = [pushes](std::size_t n, std::chrono::milliseconds limit) -> json {
        std::unique_lock<std::mutex> lock(pushes->mutex);
        if (!pushes->changed.wait_for(lock, limit, [&] { return pushes->events.size() >= n; }))
            return json();
        return pushes->events[n - 1];
    };
    const json edit = json::array({
        {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", 20.0}}}}});
    // A property-manager preview stops at the edited feature: no assembly work.
    const json preview = doc_apply_ops(part, -1, edit, false, true, false, 0, false, feature);
    REQUIRE(preview.at("rebuild").at("doc_status").at("rolled_back_to") == feature);
    CHECK_FALSE(wait_push(1, std::chrono::milliseconds(750)).is_object());
    // OK commits the same parameters with a complete build, which the assembly reuses.
    doc_apply_ops(part, -1, edit, true, true, false, 0, false);
    const json pushed = wait_push(1, std::chrono::seconds(30));
    REQUIRE(pushed.is_object());
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(pushed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE_FALSE(mesh.bodies.empty());
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(20.0));
}

TEST_CASE("assembly source refresh is asynchronous, coalesced, and fresh on reads") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "AsyncSource").at("doc_id");
    const std::string other = doc_new("part", "UnchangedSource").at("doc_id");
    const std::string assembly = doc_new("assembly", "AsyncAssembly").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / (assembly + "-async");
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        std::vector<std::string> ids;
        ~Cleanup() {
            set_cache_refresh_sink({});
            for (const auto& id : ids) for (int attempt = 0; attempt < 3000; ++attempt) {
                try { doc_close(id); break; }
                catch (const OpError& e) {
                    if (e.code != "doc_busy") break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{dir, {assembly, other, part}};
    const auto make_box = [](const std::string& id) {
        return doc_apply_ops(id, -1, json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
                {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
        }), false);
    };
    const json box = make_box(part);
    make_box(other);
    const std::string feature = box.at("id_map").at("$0");
    const auto part_path = dir / "part.step+";
    const auto other_path = dir / "other.step+";
    doc_save(part, part_path.string());
    doc_save(other, other_path.string());
    const json inserted = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", part_path.string()}}}, {"fixed", true}},
        {{"op", "asm_insert_component"}, {"source", {{"path", other_path.string()}}}, {"fixed", true},
         {"transform", {1,0,0,50, 0,1,0,0, 0,0,1,0, 0,0,0,1}}}
    }), false);
    const long initial_revision = inserted.at("revision");

    struct Gate {
        std::mutex mutex;
        std::condition_variable changed;
        bool entered = false;
        bool open = false;
        std::vector<json> events;
    };
    const auto gate = std::make_shared<Gate>();
    set_cache_refresh_sink([gate, assembly](const std::string& id, const json& response) {
        if (id != assembly) return;
        std::unique_lock<std::mutex> lock(gate->mutex);
        gate->events.push_back(response);
        const bool first = gate->events.size() == 1;
        if (first) gate->entered = true;
        gate->changed.notify_all();
        if (first) gate->changed.wait(lock, [&] { return gate->open; });
    });
    auto release = [gate] {
        {
            std::lock_guard<std::mutex> lock(gate->mutex);
            gate->open = true;
        }
        gate->changed.notify_all();
    };
    struct ReleaseGate {
        std::function<void()> release;
        ~ReleaseGate() { release(); }
    } release_gate{release};
    auto edit = [part, feature](double length) {
        return doc_apply_ops(part, -1, json::array({
            {{"op", "edit_feature"}, {"id", feature}, {"params", {{"length", length}}}}
        }), false, false);
    };
    auto first_edit = std::async(std::launch::async, [edit] { return edit(20.0); });
    bool entered;
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        entered = gate->changed.wait_for(lock, std::chrono::seconds(30), [&] { return gate->entered; });
    }
    const bool returned = first_edit.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    if (!entered || !returned) release();  // never strand the future on a failing implementation
    REQUIRE(entered);
    CHECK(returned);
    if (!returned) return;
    first_edit.get();
    std::uint64_t background = 0, dirty = 0;
    activity_counts(background, dirty);
    CHECK(background >= 1);  // a blocked publication remains hostd lifecycle work

    // The first sink is still blocked, but subsequent source edits must return
    // and collapse to a single refresh of the latest committed source.
    edit(30.0);
    edit(40.0);
    edit(50.0);
    SUBCASE("close rechecks recovery and does not wait for a blocked refresh sink") {
        auto close = std::async(std::launch::async, [=] {
            try {
                doc_close(assembly, initial_revision);
                return false;
            } catch (const OpError& e) {
                if (e.code != "stale_revision") throw;
            }
            return doc_close(assembly, initial_revision + 1);
        });
        const bool ready = close.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
        release();
        CHECK(ready);
        CHECK(close.get());
        drain_background_tasks();
        CHECK_FALSE(doc_close(assembly));
        std::lock_guard<std::mutex> lock(gate->mutex);
        CHECK(gate->events.size() == 1);
        return;
    }
    bool read_before_worker = false;
    SUBCASE("foreground read refreshes the queued source") { read_before_worker = true; }
    SUBCASE("worker drains the coalesced changes") {}
    if (read_before_worker)
        CHECK(doc_tree(assembly).at("revision") == initial_revision + 2);
    release();
    json first, latest;
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        const bool complete = gate->changed.wait_for(
            lock, std::chrono::seconds(30), [&] { return gate->events.size() >= 2; });
        REQUIRE(complete);
        first = gate->events.front();
        latest = gate->events.back();
    }
    const json current = doc_activate(assembly);
    CHECK(current.at("revision") == initial_revision + 2);
    CHECK(latest.at("revision") == current.at("revision"));
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(current.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 2);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(50.0));
    bbox(mesh.bodies[1], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(10.0));

    // The untouched instance's complete AICM chunks remain byte-identical.
    auto second_body_chunks = [](const json& response) {
        std::vector<uint8_t> out;
        chudware::aicm_handoff::Mapping map;
        std::string error;
        if (!chudware::aicm_handoff::map(response.at("tess").at("aicm_path"), map, error))
            return out;
        std::size_t pos = 12;
        bool selected = false;
        while (pos <= map.size && map.size - pos >= 12) {
            const std::string type(reinterpret_cast<const char*>(map.data + pos), 4);
            std::uint64_t size = 0;
            for (int i = 0; i < 8; ++i) size |= std::uint64_t(map.data[pos + 4 + i]) << (8 * i);
            if (size > map.size - pos - 12) break;
            if (type == "BODY") {
                if (selected) break;
                if (size >= 4) {
                    const uint8_t* id = map.data + pos + 12;
                    selected = id[0] == 2 && id[1] == 0 && id[2] == 0 && id[3] == 0;
                }
            }
            const std::size_t end = pos + 12 + static_cast<std::size_t>(size);
            if (selected) out.insert(out.end(), map.data + pos, map.data + end);
            pos = end;
        }
        chudware::aicm_handoff::unmap(map);
        return out;
    };
    const auto unchanged = second_body_chunks(first);
    REQUIRE_FALSE(unchanged.empty());
    CHECK(second_body_chunks(latest) == unchanged);
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        CHECK(gate->events.size() == 2);
    }
}

TEST_CASE("assembly source refresh commits one revision and preserves old mesh and history") {
    using namespace chudware::doc;
    const std::string source_doc = doc_new("part", "RefreshSource").at("doc_id");
    const std::string assembly = doc_new("assembly", "RefreshAssembly").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / assembly;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { set_cache_refresh_sink({}); std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto path = dir / "source.step+";
    const json box = doc_apply_ops(source_doc, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
            {"params", {{"length", 10.0}, {"width", 10.0}, {"height", 10.0}}}}}}
    }), false);
    doc_save(source_doc, path.string());
    const json initial = doc_apply_ops(assembly, -1, json::array({
        {{"op", "asm_insert_component"}, {"source", {{"path", path.string()}}}, {"fixed", true}}
    }), false);
    const std::string component = initial.at("id_map").at("$0");
    const json peer = doc_apply_ops(assembly, initial.at("revision").get<long>(), json::array({
        {{"op", "asm_edit_component"}, {"id", component}, {"name", "Peer component"}}
    }), false);
    const long old_rev = peer.at("revision");
    doc_save(assembly, (dir / "assembly.step+").string());
    doc_clear_history(assembly);
    const auto bytes_at = [](const std::string& uri) {
        chudware::aicm_handoff::Mapping mapping;
        std::string error;
        REQUIRE_MESSAGE(chudware::aicm_handoff::map(uri, mapping, error), error);
        const std::vector<uint8_t> bytes(mapping.data, mapping.data + mapping.size);
        chudware::aicm_handoff::unmap(mapping);
        return bytes;
    };
    const std::string old_uri = peer.at("tess").at("aicm_path");
    const auto old_bytes = bytes_at(old_uri);
    CHECK(doc_activate(assembly).at("revision") == old_rev);
    CHECK(doc_rebuild(assembly).at("revision") == old_rev);
    CHECK_THROWS_AS(doc_undo(assembly), OpError);
    const json reopened = doc_open((dir / "assembly.step+").string());
    const std::string reopened_id = reopened.at("doc_id");
    const long reopened_rev = reopened.at("revision");
    CHECK(doc_activate(reopened_id).at("revision") == reopened_rev);
    doc_asm_world_bodies(reopened_id, false);
    CHECK(doc_activate(reopened_id).at("revision") == reopened_rev);
    CHECK(doc_close(reopened_id));
    CHECK(doc_close(source_doc));
    CHECK(doc_asm_source_status(assembly).at("status") == "current");

    std::vector<json> published;
    set_cache_refresh_sink([&](const std::string& id, const json& response) {
        if (id == assembly) published.push_back(response);
    });
    json changed_source = box.at("tree");
    changed_source["features"][0]["params"]["length"] = 20.0;
    const auto stamp = std::filesystem::last_write_time(path);
    stepplus_save(changed_source, path.string(), {});
    std::filesystem::last_write_time(path, stamp + std::chrono::seconds(2));
    const json source_status = doc_asm_source_status(assembly);
    CHECK(source_status.at("status") == "stale");
    CHECK(source_status.at("matches") == false);
    REQUIRE(source_status.at("sources").size() == 1);
    CHECK(source_status.at("sources")[0].at("component") == component);
    CHECK(source_status.at("sources")[0].at("changed") == true);
    CHECK(source_status.at("sources")[0].at("open") == false);
    CHECK(published.empty()); // Status does not refresh the assembly.
    SUBCASE("activation publishes refresh") { doc_activate(assembly); }
    SUBCASE("forced rebuild publishes refresh") { doc_rebuild(assembly); }
    SUBCASE("revisionless world-body read publishes refresh") { doc_asm_world_bodies(assembly, false); }
    SUBCASE("guarded solve discovers refresh before accepting stale revision") {
        try {
            doc_solve_mates(assembly, json::object(), old_rev);
            FAIL("stale solve must fail");
        } catch (const OpError& e) { CHECK(e.code == "stale_revision"); }
    }
    REQUIRE(published.size() == 1);
    CHECK(published[0].at("revision") == old_rev + 1);
    const json refreshed = doc_activate(assembly);
    CHECK(refreshed.at("revision") == old_rev + 1);
    CHECK(doc_asm_source_status(assembly).at("status") == "current");
    bool dirty = false;
    const json listed = doc_list();
    for (const auto& item : listed.at("docs"))
        if (item.at("doc_id") == assembly) dirty = item.at("dirty").get<bool>();
    CHECK(dirty);
    CHECK(refreshed.at("tree").at("components")[0].at("name") == "Peer component");
    CHECK(bytes_at(old_uri) == old_bytes);
    CHECK(bytes_at(refreshed.at("tess").at("aicm_path")) != old_bytes);
    render::DocMesh mesh;
    std::string error;
    REQUIRE_MESSAGE(render::loadAicmFile(refreshed.at("tess").at("aicm_path"), mesh, error), error);
    REQUIRE(mesh.bodies.size() == 1);
    double lo[3], hi[3];
    bbox(mesh.bodies[0], lo, hi);
    CHECK(hi[0] - lo[0] == doctest::Approx(20.0));
    CHECK(doc_activate(assembly).at("revision") == old_rev + 1);
    CHECK(published.size() == 1);
    CHECK_THROWS_AS(doc_solve_mates(assembly, json::object(), old_rev), OpError);
    try {
        doc_apply_ops(assembly, old_rev, json::array({
            {{"op", "asm_edit_component"}, {"id", component}, {"name", "Stale"}}
        }), false);
        FAIL("stale apply must fail");
    } catch (const OpError& e) { CHECK(e.code == "stale_revision"); }
    const json undone = doc_undo(assembly);
    CHECK(undone.at("revision") == old_rev + 2);
    CHECK(undone.at("tree").at("components").size() == 1);
    CHECK(undone.at("tree").at("components")[0].at("name") == "Peer component");
    CHECK(doc_redo(assembly).at("revision") == old_rev + 3);
    CHECK(doc_close(assembly));
}

TEST_CASE("assembly display reuse follows explode changes and released handoffs") {
    using namespace chudware::doc;
    const std::string seed = doc_new("assembly", "DisplayReuse").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / seed;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto source = dir / "block.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(10, 20, 30).Shape(), source.string().c_str()));
    const auto path = dir / "assembly.step+";
    stepplus_save(json{
        {"schema", "aicad.asm/1"}, {"name", "DisplayReuse"},
        {"components", json::array({
            {{"id", "block"}, {"source", {{"path", source.string()}}}, {"fixed", true}}
        })},
        {"mates", json::array()},
        {"explode", json::array({
            {{"component", "block"}, {"vector", {1, 0, 0}}, {"distance", 100.0}}
        })}
    }, path.string(), {});
    const json opened = doc_open(path.string());
    const std::string id = opened.at("doc_id");
    std::string displayed;
    auto check_display = [&](const json& response, double x) {
        render::DocMesh mesh;
        std::string error;
        const std::string uri = response.at("tess").at("aicm_path");
        // Physical names are process-scoped. Identical packets may be
        // shared by multiple documents, including in the file fallback.
        if (chudware::aicm_handoff::is_shm_uri(uri))
            CHECK(uri.find("chudware_p") != std::string::npos);
        else
            CHECK(std::filesystem::is_regular_file(std::filesystem::u8path(uri)));
        CHECK(uri.find(id + "_r") == std::string::npos);
        displayed = uri;
        REQUIRE_MESSAGE(render::loadAicmFile(uri, mesh, error), error);
        REQUIRE(mesh.bodies.size() == 1);
        double lo[3], hi[3];
        bbox(mesh.bodies[0], lo, hi);
        CHECK(lo[0] == doctest::Approx(x));
        CHECK(hi[0] == doctest::Approx(x + 10.0));
        CHECK(response.at("revision") == opened.at("revision"));
    };
    check_display(doc_activate(id), 0.0);
    check_display(doc_set_explode_state(id, true, 0.5), 50.0);
    doc_save(id, (dir / "autosave.step+").string(), true);
    check_display(doc_activate(id), 50.0);
    check_display(doc_activate(id), 50.0);
    check_display(doc_set_explode_state(id, true, 1.0), 100.0);
    check_display(doc_set_explode_state(id, false, 1.0), 0.0);
    chudware::aicm_handoff::Mapping pinned;
    std::string error;
    REQUIRE_MESSAGE(chudware::aicm_handoff::map(displayed, pinned, error), error);
    REQUIRE(pinned.size > 0);
    const std::vector<uint8_t> original(pinned.data, pinned.data + pinned.size);
    chudware::aicm_handoff::release_doc(id);
    check_display(doc_activate(id), 0.0);
    doc_close(id);
    CHECK(std::equal(original.begin(), original.end(), pinned.data));
    doc_close(seed);
}

TEST_CASE("assembly without explode steps explodes automatically out of its parent") {
    using namespace chudware::doc;
    const std::string seed = doc_new("assembly", "AutoExplode").at("doc_id");
    const auto dir = std::filesystem::temp_directory_path() / seed;
    std::filesystem::create_directories(dir);
    struct Cleanup {
        std::filesystem::path dir;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    } cleanup{dir};
    const auto base = dir / "base.brep";
    const auto pin = dir / "pin.brep";
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(100, 100, 20).Shape(), base.string().c_str()));
    REQUIRE(BRepTools::Write(BRepPrimAPI_MakeBox(10, 10, 10).Shape(), pin.string().c_str()));
    const auto path = dir / "assembly.step+";
    // Two pins half sunk into the base's top face at the same spot: both must leave through
    // +Z (the 5 mm exit, not the 45 mm side exits) and stack instead of overlapping.
    const json at = {1, 0, 0, 45, 0, 1, 0, 45, 0, 0, 1, 15, 0, 0, 0, 1};
    stepplus_save(json{
        {"schema", "aicad.asm/1"}, {"name", "AutoExplode"},
        {"components", json::array({
            {{"id", "base"}, {"source", {{"path", base.string()}}}, {"fixed", true}},
            {{"id", "pin_a"}, {"source", {{"path", pin.string()}}}, {"fixed", true}, {"transform", at}},
            {{"id", "pin_b"}, {"source", {{"path", pin.string()}}}, {"fixed", true}, {"transform", at}},
        })},
        {"mates", json::array()},
        {"explode", json::array()}
    }, path.string(), {});
    const std::string id = doc_open(path.string()).at("doc_id");
    const json r = doc_set_explode_state(id, true, 1.0);
    const json& ex = r.at("explode");
    CHECK(ex.at("automatic") == true);
    std::map<std::string, std::array<double, 3>> vec;
    for (const json& c : ex.at("components"))
        vec[c.at("component")] = {c.at("vector")[0], c.at("vector")[1], c.at("vector")[2]};
    CHECK(vec.count("base") == 0);
    REQUIRE(vec.count("pin_a") == 1);
    REQUIRE(vec.count("pin_b") == 1);
    for (const auto& [cid, v] : vec) {
        CAPTURE(cid);
        CHECK(v[0] == doctest::Approx(0.0));
        CHECK(v[1] == doctest::Approx(0.0));
        CHECK(v[2] > 5.0);  // fully out of the base (pin bottom at z=15, base top at z=20)
    }
    // Stacked: one pin's exploded box sits fully above the other's.
    CHECK(std::abs(vec["pin_a"][2] - vec["pin_b"][2]) >= 10.0);
    // Framing boxes: the whole assembly collapsed, and everything up to the top pin exploded.
    const json& bounds = ex.at("bounds");
    CHECK(bounds.at("collapsed").at("max")[2].get<double>() == doctest::Approx(25.0).epsilon(1e-3));
    CHECK(bounds.at("exploded").at("max")[2].get<double>() ==
          doctest::Approx(25.0 + std::max(vec["pin_a"][2], vec["pin_b"][2])).epsilon(1e-3));
    CHECK(bounds.at("exploded").at("min")[2].get<double>() == doctest::Approx(0.0).epsilon(1e-3));

    const json world = doc_asm_world_bodies(id, true, false);
    for (const json& b : world.at("bodies"))
        if (b.at("component") != "base")
            CHECK(b.at("bbox").at("min")[2].get<double>() > 20.0);
    // The parts take turns: half way, each has made the moves of the steps that are done.
    // Collapsed returns every body home.
    REQUIRE(ex.at("stages").get<int>() >= 1);
    CHECK(ex.at("stuck").empty());
    double half_z = 0.0;
    for (const json& c : ex.at("components"))
        if (c.at("component") == "pin_a")
            for (const json& leg : c.at("path"))
                half_z += leg.at("vector")[2].get<double>() *
                          std::clamp(0.5 * ex.at("stages").get<int>() - leg.at("stage").get<int>(), 0.0, 1.0);
    doc_set_explode_state(id, true, 0.5);
    const json half = doc_asm_world_bodies(id, true, false);  // a loop over a temporary's member dangles
    for (const json& b : half.at("bodies"))
        if (b.at("component") == "pin_a")
            CHECK(b.at("bbox").at("min")[2].get<double>() == doctest::Approx(15.0 + half_z));
    doc_set_explode_state(id, false, 1.0);
    const json collapsed = doc_asm_world_bodies(id, true, false);
    for (const json& b : collapsed.at("bodies"))
        if (b.at("component") != "base")
            CHECK(b.at("bbox").at("min")[2].get<double>() == doctest::Approx(15.0));
    // A wider spacing moves the parts further apart; the setting stays until it is changed.
    const json wide = doc_set_explode_state(id, true, 1.0, 2.0).at("explode");
    CHECK(wide.at("spacing") == 2.0);
    CHECK(wide.at("bounds").at("exploded").at("max")[2].get<double>() >
          bounds.at("exploded").at("max")[2].get<double>() + 1.0);
    CHECK(doc_set_explode_state(id, true, 1.0).at("explode").at("spacing") == 2.0);
    doc_close(id);
    doc_close(seed);
}

// P0 DEADLOCK REGRESSION: a rejected op batch must NOT leave the process-global session
// mutex held. Before the fix this was already RAII-safe for a C++ OpError (a lock_guard
// releases on unwind), but the bug report paired it with the access-violation path that
// orphaned the lock under /EHsc — after which EVERY subsequent doc_* call on the same
// worker thread re-locked the still-held non-recursive mutex and threw std::system_error
// EDEADLK ("resource deadlock would occur"), bricking ALL documents. This test pins the
// invariant for the deterministic (C++-exception) case: a rejected batch on doc A, then
// a full sequence of locked calls on BOTH a SECOND doc B and doc A itself, all succeed —
// no deadlock, no error leak across docs. (doctest runs cases on one thread, so a held
// lock would surface here as exactly the EDEADLK the users saw.)
TEST_CASE("P0: a rejected batch never deadlocks subsequent calls on any doc") {
    using chudware::doc::doc_new;
    using chudware::doc::doc_apply_ops;
    using chudware::doc::doc_tree;
    using chudware::doc::doc_list;
    using chudware::doc::doc_rebuild;
    auto dimv = [](double v) { return json{{"value", v}, {"expr", nullptr}}; };

    json na = doc_new("part", "DeadlockA");
    const std::string a = na.at("doc_id").get<std::string>();
    json nb = doc_new("part", "DeadlockB");
    const std::string b = nb.at("doc_id").get<std::string>();

    // Reject a batch on doc A (validates, then fails to compile -> in-band rejection, doc
    // unchanged). doc_apply_ops RETURNS (no throw, per the batch-atomicity contract): the
    // failing feature's status is ok:false. The lock is RAII-released either way, so this
    // pins the no-deadlock invariant for the deterministic rejection path.
    json badops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Nope"},
             {"params", {{"radius", dimv(3)}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}},
    });
    json badresp;
    CHECK_NOTHROW(badresp = doc_apply_ops(a, -1, badops, false));
    bool any_failed = false;
    for (const json& st : badresp.at("rebuild").at("feature_status"))
        if (!st.value("ok", true)) any_failed = true;
    REQUIRE(any_failed);  // the batch was rejected in-band (some feature_status ok:false)

    // If the lock had been orphaned, the VERY NEXT lock acquisition on this thread would
    // throw std::system_error EDEADLK. Drive a spread of locked entry points on BOTH docs:
    CHECK_NOTHROW(doc_list());                 // global registry read
    CHECK_NOTHROW(doc_tree(a));                // doc A still reachable
    CHECK_NOTHROW(doc_tree(b));                // doc B not poisoned by A's failure
    CHECK_NOTHROW(doc_rebuild(b));             // a heavier locked op on B

    // And a real edit on doc B still commits (the lock truly is free, not just probed).
    json okops = json::array({
        json{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Blk"},
             {"params", {{"length", dimv(10)}, {"width", dimv(10)}, {"height", dimv(10)}}}}}},
    });
    json okresp;
    CHECK_NOTHROW(okresp = doc_apply_ops(b, -1, okops, false));
    CHECK(okresp.value("volume", 0.0) == doctest::Approx(1000.0).epsilon(0.02));

    // Doc A is unchanged (the rejected batch was a no-op) and still editable afterwards.
    CHECK(doc_tree(a).at("tree").at("features").size() == 0);
    CHECK_NOTHROW(doc_apply_ops(a, -1, okops, false));
}

TEST_CASE("doc_list and document minting stay responsive while another document is busy") {
    using namespace chudware::doc;
    using Clock = std::chrono::steady_clock;
    const json created = doc_new("part", "BusySummary");
    const std::string a = created.at("doc_id");
    const std::string name = created.at("name");
    const std::string b = doc_new("part", "BusySummaryOther").at("doc_id");
    json expected;
    const json initially_listed = doc_list();
    for (const json& entry : initially_listed.at("docs"))
        if (entry.at("doc_id") == a) expected = entry;
    REQUIRE(expected.is_object());

    // Refresh must happen at mutation exit, not just when doc_list gets a free lock.
    const json added = doc_apply_ops(a, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
             {"params", {{"length", 10.0}, {"width", 8.0}, {"height", 6.0}}}}}}
    }), false);
    expected["revision"] = added.at("revision");
    expected["dirty"] = true;
    expected["feature_count"] = 1;
    expected["empty"] = false;

    struct Barrier {
        std::atomic<bool> held{false};
        std::atomic<bool> release{false};
    } barrier;
    std::exception_ptr worker_error;
    std::thread writer([&] {
        try {
            with_doc_lock_for_testing(a, [](void* context) {
                auto& state = *static_cast<Barrier*>(context);
                const auto deadline = Clock::now() + std::chrono::seconds(3);
                state.held.store(true, std::memory_order_release);
                while (!state.release.load(std::memory_order_acquire) && Clock::now() < deadline)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }, &barrier);
        } catch (...) {
            worker_error = std::current_exception();
        }
    });
    // Guarantees release/join even if a response-shape assertion throws.
    struct Join {
        Barrier& barrier;
        std::thread& writer;
        ~Join() {
            barrier.release.store(true, std::memory_order_release);
            if (writer.joinable()) writer.join();
        }
    } join{barrier, writer};
    const auto ready_deadline = Clock::now() + std::chrono::seconds(1);
    while (!barrier.held.load(std::memory_order_acquire) && Clock::now() < ready_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    REQUIRE(barrier.held.load(std::memory_order_acquire));

    const auto listed_at = Clock::now();
    const json listed = doc_list();
    CHECK(Clock::now() - listed_at < std::chrono::seconds(1));
    json busy;
    for (const json& entry : listed.at("docs"))
        if (entry.at("doc_id") == a) busy = entry;
    REQUIRE(busy.is_object());
    CHECK(busy.value("busy", false));
    busy.erase("busy");
    CHECK(busy == expected);  // every existing response field survives the busy path

    const auto minted_at = Clock::now();
    const json minted = doc_new("part", name);
    CHECK(Clock::now() - minted_at < std::chrono::seconds(1));
    CHECK(minted.at("name") != name);  // busy document still reserves its display name

    const auto resumed_at = Clock::now();
    const json fresh = doc_new("part", "BusySummaryResume", true);
    const json resumed = doc_new("part", fresh.at("name").get<std::string>(), true);
    CHECK(Clock::now() - resumed_at < std::chrono::seconds(1));
    CHECK(resumed.at("doc_id") == fresh.at("doc_id"));
    CHECK(resumed.value("reused", false));

    const auto edited_at = Clock::now();
    const json other = doc_apply_ops(b, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Other"},
             {"params", {{"length", 2.0}, {"width", 3.0}, {"height", 4.0}}}}}}
    }), false);
    CHECK(Clock::now() - edited_at < std::chrono::seconds(1));
    CHECK(other.at("volume").get<double>() == doctest::Approx(24.0));
    barrier.release.store(true, std::memory_order_release);
    writer.join();
    CHECK(worker_error == nullptr);
    const json finally_listed = doc_list();
    for (const json& entry : finally_listed.at("docs"))
        if (entry.at("doc_id") == a) {
            CHECK_FALSE(entry.contains("busy"));
            CHECK(entry == expected);
        }
    CHECK(doc_close(a));
    CHECK(doc_close(b));
    CHECK(doc_close(minted.at("doc_id").get<std::string>()));
    CHECK(doc_close(fresh.at("doc_id").get<std::string>()));
}

TEST_CASE("doc_apply_ops rejection preserves the committed revision AICM") {
    using namespace chudware::doc;
    bool with_tess = true;
    SUBCASE("display response") {}
    SUBCASE("mesh response opt-out") { with_tess = false; }
    const std::string id = doc_new("part", "RejectedMesh").at("doc_id");
    const json committed = doc_apply_ops(id, -1, json::array({
        {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Block"},
             {"params", {{"length", 10.0}, {"width", 8.0}, {"height", 6.0}}}}}}
    }), false);
    const auto bytes_at = [](const std::string& uri) {
        chudware::aicm_handoff::Mapping mapping;
        std::string error;
        REQUIRE_MESSAGE(chudware::aicm_handoff::map(uri, mapping, error), error);
        const std::vector<uint8_t> bytes(mapping.data, mapping.data + mapping.size);
        chudware::aicm_handoff::unmap(mapping);
        return bytes;
    };
    const std::string uri = committed.at("tess").at("aicm_path");
    REQUIRE_FALSE(uri.empty());
    const auto before = bytes_at(uri);
    const std::string box = committed.at("tree").at("features")[0].at("id");
    // Change surviving geometry BEFORE the failing feature, so the rejected
    // compile's mesh is observably different from the committed one.
    const json rejected = doc_apply_ops(id, -1, json::array({
        {{"op", "edit_feature"}, {"id", box}, {"params", {{"length", 25.0}}}},
        {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "BadFillet"},
             {"params", {{"radius", 3.0}}},
             {"refs", {{"edges", json{{"of", "edge"}, {"surf", "round"}}}}}}}}
    }), false, with_tess);
    REQUIRE(rejected.contains("rejected_tree"));
    CHECK(rejected.at("revision") == committed.at("revision"));
    CHECK(rejected.at("tree") == committed.at("tree"));
    CHECK(rejected.contains("tess") == with_tess);
    bool failed = false;
    for (const json& status : rejected.at("rebuild").at("feature_status"))
        failed = failed || !status.value("ok", true);
    CHECK(failed);
    // Check before a fresh query could repair an accidentally overwritten key.
    CHECK(bytes_at(uri) == before);
    if (with_tess) CHECK(rejected.at("tess") == committed.at("tess"));
    const json fresh = doc_activate(id);
    CHECK(fresh.at("revision") == committed.at("revision"));
    CHECK(fresh.at("tess") == committed.at("tess"));
    CHECK(bytes_at(fresh.at("tess").at("aicm_path").get<std::string>()) == before);
    CHECK(doc_close(id));
}

// A step that hangs or crashes inside the geometry kernel. Such a step cost every open part and
// every running agent its session: the daemon could only end itself an hour later.
namespace {

struct Setting {
    const char* name;
    Setting(const char* n, const std::string& value) : name(n) { set(value); }
    ~Setting() { set(""); }
    void set(const std::string& value) const {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        if (value.empty()) unsetenv(name);
        else setenv(name, value.c_str(), 1);
#endif
    }
};

json add_box(const char* name, double size) {
    return json::array({{{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", name},
        {"params", {{"length", size}, {"width", size}, {"height", size}}}}}}});
}

std::string first_failure(const json& reply) {
    for (const json& status : reply.at("rebuild").at("feature_status"))
        if (!status.value("ok", true)) return status.value("error", std::string("(no error)"));
    return {};
}

template <class F>
bool within(std::chrono::seconds limit, F&& ready) {
    const auto until = std::chrono::steady_clock::now() + limit;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= until) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

bool nothing_left_running() {
    return within(std::chrono::seconds(30), [] {
        return chudware::doc::compile_progress().at("abandoned").get<int>() == 0;
    });
}

}  // namespace

TEST_CASE("a step that hangs or crashes is refused and costs nothing else") {
    using namespace chudware::doc;
    bool crash = false;
    SUBCASE("hangs") {}
#ifdef CHUDWARE_CRASH_RESCUE
    SUBCASE("crashes") { crash = true; }
#endif
    const double size = crash ? 40 : 30;  // the engine remembers a step it gave up
    const std::string part = doc_new("part", "Bracket").at("doc_id");
    const std::string other = doc_new("part", "Other").at("doc_id");
    const json before = doc_apply_ops(part, -1, add_box("Base", 20), false);
    const json tree = doc_tree(part);

    const Setting limit("CHUDWARE_BUILD_STEP_S", "1");
    const Setting fault("CHUDWARE_TEST_BUILD_FAULT", crash ? "crash:Stuck" : "hang:Stuck");
    const json refused = doc_apply_ops(part, -1, add_box("Stuck", size), false);
    const std::string why = first_failure(refused);
    CAPTURE(why);
    CHECK(why.find(crash ? "crashed on this step" : "did not finish within") != std::string::npos);
    CHECK(refused.contains("rejected_tree"));
    CHECK(doc_tree(part) == tree);

    // Sent again it fails at once: the limit is not waited for, the crash not repeated.
    limit.set("600");
    const auto start = std::chrono::steady_clock::now();
    CHECK(first_failure(doc_apply_ops(part, -1, add_box("Stuck", size), false)) == why);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(20));

    // This part and the others go on, also with another step of that name.
    fault.set("");
    CHECK(first_failure(doc_apply_ops(other, -1, add_box("Block", 5), false)).empty());
    const json changed = doc_apply_ops(part, -1, add_box("Stuck", size + 1), false);
    CHECK(first_failure(changed).empty());
    CHECK(changed.at("revision").get<long>() > before.at("revision").get<long>());
    CHECK(doc_undo(part).at("tree").at("features").size() == 1);

    const json last = compile_progress().at("stopped").back();
    CHECK(last.at("reason") == (crash ? "crashed" : "timed_out"));
    CHECK(last.at("feature_name") == "Stuck");
    CHECK(nothing_left_running());
}

#ifdef CHUDWARE_CRASH_RESCUE
TEST_CASE("a crash among the kernel's helper threads fails only that step") {
    using namespace chudware::doc;
    const char* kind = "crash-helper:Stuck";
    double size = 60;
    SUBCASE("on a helper") {}
    SUBCASE("on the build's own thread, beside helpers") { kind = "crash-beside:Stuck"; size = 70; }
    const std::string part = doc_new("part", "Shared").at("doc_id");
    const std::string other = doc_new("part", "Apart").at("doc_id");
    doc_apply_ops(part, -1, add_box("Base", 20), false);
    const json tree = doc_tree(part);

    // More often than there are helpers: a crash must not use one up.
    for (int i = 0; i < 40; ++i) {
        const Setting fault("CHUDWARE_TEST_BUILD_FAULT", kind);
        const std::string why =
            first_failure(doc_apply_ops(part, -1, add_box("Stuck", size), false));
        CAPTURE(why);
        REQUIRE(why.find("the geometry kernel crashed on this step") != std::string::npos);
    }
    CHECK(doc_tree(part) == tree);
    CHECK(first_failure(doc_apply_ops(other, -1, add_box("Block", 5), false)).empty());
    CHECK(first_failure(doc_apply_ops(part, -1, add_box("Stuck", size), false)).empty());
    CHECK(nothing_left_running());
}

TEST_CASE("a kernel crash on a pool thread is an error like any other") {
    std::atomic<int> unwound{0}, calls{0};
    struct Noted {
        std::atomic<int>& count;
        ~Noted() { ++count; }
    };
    const auto convert = [&](int i) {
        const Noted noted{unwound};
        if (i == 3) GeomConvert::CurveToBSplineCurve(Handle(Geom_Curve)());  // reads the null curve
        ++calls;
    };
    geom::install_kernel_signal_handlers();
    chudware::pool::ThreadPool pool(4);
    CHECK_THROWS_WITH_AS(pool.parallel_for(16, convert), doctest::Contains("TK"),
                         std::runtime_error);
    CHECK(unwound == calls + 1);
    pool.parallel_for(3, convert);
}
#endif

TEST_CASE("a stuck edit can be stopped while other parts are edited") {
    using namespace chudware::doc;
    const std::string part = doc_new("part", "Held").at("doc_id");
    const std::string other = doc_new("part", "Free").at("doc_id");
    doc_apply_ops(part, -1, add_box("Base", 20), false);
    const json tree = doc_tree(part);
    CHECK(stop_builds(part).at("stopped").empty());

    const Setting fault("CHUDWARE_TEST_BUILD_FAULT", "hang:Stuck");
    auto edit = std::async(std::launch::async, [&] {
        return doc_apply_ops(part, -1, add_box("Stuck", 50), false);
    });
    REQUIRE(within(std::chrono::seconds(20), [] {
        const json progress = compile_progress();
        for (const json& row : progress.at("compiles"))
            if (row.value("feature_name", std::string()) == "Stuck") return true;
        return false;
    }));
    CHECK(first_failure(doc_apply_ops(other, -1, add_box("Block", 5), false)).empty());
    CHECK(stop_builds(other).at("stopped").empty());
    CHECK(edit.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);

    CHECK(stop_builds(part).at("stopped").size() == 1);
    REQUIRE(edit.wait_for(std::chrono::seconds(20)) == std::future_status::ready);
    CHECK(first_failure(edit.get()).find("stopped on request") != std::string::npos);
    CHECK(doc_tree(part) == tree);

    // Stopping says nothing about the step, so it may be tried again.
    fault.set("");
    CHECK(first_failure(doc_apply_ops(part, -1, add_box("Stuck", 50), false)).empty());
    CHECK(nothing_left_running());
}

TEST_CASE("bodies meshed side by side are the ones meshed in turn") {
    using namespace chudware::doc;
    auto& pool = chudware::pool::shared();
    struct Restore {
        int workers;
        ~Restore() { chudware::pool::shared().set_max_workers(workers); }
    } restore{pool.max_workers()};

    // Bodies of several kinds, one of them split: its halves share a face.
    json features = json::array({
        json{{"id", "stock"}, {"type", "box"}, {"length", 40.0}, {"width", 20.0}, {"height", 10.0}},
        json{{"id", "halves"}, {"type", "split"}, {"tool", "plane.right"}, {"keep", "both"}},
    });
    for (int i = 0; i < 9; ++i) {
        const json at = json::array({60.0 * (i + 1), 0.0, 0.0});
        const std::string id = "new" + std::to_string(i);
        if (i % 3 == 0)
            features.push_back({{"id", id}, {"type", "cylinder"}, {"radius", 4.0 + i}, {"height", 9.0},
                                {"at", at}, {"mode", "new"}});
        else if (i % 3 == 1)
            features.push_back({{"id", id}, {"type", "torus"}, {"major_r", 9.0 + i}, {"minor_r", 2.0},
                                {"at", at}, {"mode", "new"}});
        else
            features.push_back({{"id", id}, {"type", "sphere"}, {"radius", 5.0 + i}, {"at", at},
                                {"mode", "new"}});
    }
    const json first{{"features", features}};
    json edited = first;  // some bodies come from the cache now, with another look
    edited["features"][2]["height"] = 14.0;
    edited["features"][4]["radius"] = 6.5;
    edited["features"].push_back({{"id", "last"}, {"type", "cylinder"}, {"radius", 3.0},
                                  {"height", 5.0}, {"at", {-90.0, 0.0, 0.0}}, {"mode", "new"}});
    edited["appearances"] = {{"b1", {{"color", {0.9, 0.1, 0.2}}}}, {"b5", {{"color", {0.1, 0.8, 0.2}}}}};

    const auto build = [&](int workers) {
        pool.set_max_workers(workers);
        const auto cache = make_compile_cache();
        std::vector<CompileResult> made;
        for (const json& doc : {first, edited}) {
            made.push_back(compile_document(doc, json::object(), cache.get()));
            for (const FeatureStatus& status : made.back().statuses) {
                INFO(status.id << ": " << status.error);
                CHECK(status.ok);
            }
        }
        return made;
    };
    const auto in_turn = build(1);
    REQUIRE(in_turn[0].body_count == 11);
    REQUIRE(in_turn[1].body_count == 12);
    CHECK(in_turn[1].features_reused > 0);
    for (int run = 0; run < 3; ++run) {
        const auto together = build(4);
        for (std::size_t i = 0; i < in_turn.size(); ++i) {
            CHECK(together[i].aicm == in_turn[i].aicm);
            CHECK(together[i].volume == in_turn[i].volume);
        }
    }
}

TEST_CASE("a body no worker has started is left to the caller") {
    using namespace chudware::doc;
    auto& pool = chudware::pool::shared();
    struct Restore {
        int workers;
        ~Restore() { chudware::pool::shared().set_max_workers(workers); }
    } restore{pool.max_workers()};
    pool.set_max_workers(2);
    const auto quality = ::geom::DisplayQuality::Standard;
    const auto boxes = [](bool ahead) {
        std::vector<MeshAhead::Body> bodies;
        for (int i = 0; i < 4; ++i)
            bodies.push_back({BRepPrimAPI_MakeBox(10.0 + i, 10.0, 10.0).Shape(), ahead});
        return bodies;
    };

    // Assembly components compile on the pool's workers. All of them may wait for a mesh at once.
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    std::vector<std::future<void>> busy;
    for (int i = 0; i < 2; ++i) busy.push_back(pool.submit([released] { released.wait(); }));
    {
        MeshAhead ahead(boxes(true), quality);
        for (std::size_t i = 0; i < 4; ++i) CHECK_FALSE(ahead.take(i));
    }
    release.set_value();
    for (std::future<void>& task : busy) task.get();
    pool.wait();

    // With a worker free, whatever it started comes back complete.
    const auto bodies = boxes(true);
    MeshAhead ahead(bodies, quality);
    pool.wait();
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        const auto mesh = ahead.take(i);
        REQUIRE(mesh);
        CHECK(mesh->faces.size() == 6);
        CHECK(mesh->idx.size() == 36);
    }

    // One that shares its faces with a body the caller keeps is left alone too.
    auto shared = boxes(true);
    shared[1] = {shared[0].shape, false};
    MeshAhead partly(shared, quality);
    pool.wait();
    CHECK_FALSE(partly.take(0));
    CHECK_FALSE(partly.take(1));
    CHECK(partly.take(2));
    CHECK(partly.take(3));
}
