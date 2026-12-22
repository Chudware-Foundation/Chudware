#include "scenarios_ux_internal.h"
#include "ui/feature_tree.h"
#include "../core/app_state.h"
#include "../render/aicm_loader.h"
#include "../app_commands.h"
#include "asm_panels.h"
#include "property_manager.h"
#include "sim_manager.h"
#include "sketch3d_mode.h"
#include "ui_audit.h"
#include "layout.h"
#include "firmware/fw_workspace.h"
#include "miniz.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <future>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace scenario_detail {

static bool uxCachedMeshWidth(const std::shared_ptr<render::DocMesh>& mesh, float expected) {
    if (!mesh) return false;
    for (const auto& entry : mesh->bodyBBoxCache)
        if (std::abs((entry.second[3] - entry.second[0]) - expected) < 0.02f) return true;
    return false;
}

static bool uxClickFeatureRow(const char* name) {
    return uxTryActivate(std::string("feature-row:") + name, name, "FeatureManager",
                         [&]() { return uxFeatureRow(name); });
}

static bool uxRightClickFeatureRow(const char* name) {
    return uxTryActivate(std::string("feature-row-right:") + name, name, "FeatureManager",
                         [&]() { return uxFeatureRow(name); }, true, true, 1,
                         "right-click feature tree row");
}

// A real authored failed-history file, with its original thumbnail and metadata,
// deliberately omitting derived geometry/cache members so native open rebuilds it.
static bool uxWriteFailedHistory(const std::string& source, const std::string& dest) {
    mz_zip_archive input{};
    if (!uxCheck("copy_fixture_read_archive", mz_zip_reader_init_file(&input, source.c_str(), 0),
                 {{"source", source}})) return false;
    auto entry = [&](const char* name, std::string& out) {
        size_t size = 0;
        void* bytes = mz_zip_reader_extract_file_to_heap(&input, name, &size, 0);
        if (!bytes) return false;
        out.assign(static_cast<const char*>(bytes), size);
        mz_free(bytes);
        return true;
    };
    std::string thumb, meta, document;
    const bool read = entry("thumbnail.png", thumb) && entry("meta.json", meta) &&
                      entry("document.json", document);
    mz_zip_reader_end(&input);
    auto tree = nlohmann::json::parse(document, nullptr, false);
    if (!uxCheck("copy_fixture_authored_document", read && tree.is_object() &&
                 tree.contains("features") && tree["features"].is_array(),
                 {{"source", source}})) return false;
    tree["features"].push_back({{"id", "fixture_broken"}, {"type", "unsupported_feature"},
                                {"params", nlohmann::json::object()}, {"refs", nlohmann::json::object()}});
    document = tree.dump(2);
    mz_zip_archive output{};
    const bool opened = mz_zip_writer_init_file(&output, dest.c_str(), 0);
    const bool written = opened &&
        mz_zip_writer_add_mem(&output, "thumbnail.png", thumb.data(), thumb.size(), MZ_NO_COMPRESSION) &&
        mz_zip_writer_add_mem(&output, "meta.json", meta.data(), meta.size(), MZ_BEST_SPEED) &&
        mz_zip_writer_add_mem(&output, "document.json", document.data(), document.size(), MZ_BEST_SPEED) &&
        mz_zip_writer_finalize_archive(&output);
    if (opened) mz_zip_writer_end(&output);
    return uxCheck("copy_fixture_written", written, {{"destination", dest}, {"tree", tree}});
}

void UxQualityFrame::featureRecovery() {
    auto& st = app;
    auto& s = shot;
    std::string error;
    switch (s.step) {
    case 4400: {
        if (!uxSheetFixture(st, SheetFixture::SuppressedBend)) return;
        const auto refused = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "set_suppressed"}, {"id", s.feature}, {"value", false}}
        }));
        if (!uxCheck("feature_native_atomic_refusal", !refused.ok && refused.rejected &&
                     refused.unchanged && !refused.error_message.empty() &&
                     st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.revision() == s.baseline["revision"],
                     {{"error", refused.error_message}, {"candidate_status", refused.feature_status},
                      {"tree", st.docMirror.tree()}})) return;
        s.baseline["rejection"] = refused.error_message;
        st.selectedFeatureId = s.feature;
        st.treeScrollToSelection = true;
        st.leftPaneTab = AppState::LP_FeatureManager;
        uxNext(4401, 8); return;
    }
    case 4401:
        if (uxRightClickFeatureRow("Bend [S]")) uxNext(4402, 0);
        return;
    case 4402:
        if (uxClick("Unsuppress")) uxNext(4403, 3);
        return;
    case 4403: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        nlohmann::json feedback = nlohmann::json::array();
        const std::string reason = s.baseline.value("rejection", std::string());
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.level == ui::ToastLevel::Error && toast.msg.find("unsuppress failed:") == 0) {
                    feedback.push_back(toast.msg);
                    found = found || (!reason.empty() && toast.msg.find(reason) != std::string::npos);
                }
        }
        const auto mass = uxMass(st);
        if (!uxCheck("feature_rejection_visible_without_mutation", found &&
                     st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.revision() == s.baseline["revision"] &&
                     st.docMirror.featureStatus() == s.baseline["status"] && st.hasDocMesh &&
                     uxSolid(mass) && std::abs(mass.value("volume_mm3", 0.0) -
                                               s.baseline["mass"].value("volume_mm3", 0.0)) < 1e-6,
                     {{"feedback", feedback}, {"native_reason", reason}, {"tree", st.docMirror.tree()},
                      {"status", st.docMirror.featureStatus()}, {"mass", mass}})) return;
        shoot("feature_rejection_feedback"); uxNext(4404); return;
    }
    case 4404:
        uxRegressionDone("feature_rejection", 4450); return;

    case 4450:
        if (!uxSheetFixture(st, SheetFixture::LinkedBend)) return;
        st.selectedFeatureId = s.box;
        st.treeScrollToSelection = true;
        st.leftPaneTab = AppState::LP_FeatureManager;
        uxNext(4451, 8); return;
    case 4451:
        if (uxRightClickFeatureRow("Base")) uxNext(4452, 0);
        return;
    case 4452:
        if (uxClick("Suppress")) uxNext(4453, 3);
        return;
    case 4453: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (st.hasDocMesh && pipingNow() - s.stepStart < 2.0) return;
        const auto& tree = st.docMirror.tree();
        const auto bend = uxStatus(st.docMirror.featureStatus(), s.feature);
        std::string warning;
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.level == ui::ToastLevel::Warn && toast.msg.find("Bend") != std::string::npos)
                    warning = toast.msg;
        }
        if (!uxCheck("feature_rollback_visible", warning.find("Roll to End") != std::string::npos &&
                     warning.find("set_rollback") == std::string::npos &&
                     tree.value("rollback_after", std::string()) == s.box &&
                     st.docMirror.revision() == s.baseline["revision"].get<int>() + 1 &&
                     bend.is_object() && bend.value("rolled_back", false) &&
                     !st.hasDocMesh && st.bodyBBoxCache.empty(),
                     {{"warning", warning}, {"tree", tree}, {"bend", bend},
                      {"mesh", st.hasDocMesh}, {"bounds", st.bodyBBoxCache.size()}})) return;
        shoot("feature_rollback_feedback"); uxNext(4454); return;
    }
    case 4454:
        if (uxRightClickFeatureRow("Base [S]")) uxNext(4455, 0);
        return;
    case 4455:
        if (uxClick("Unsuppress")) uxNext(4456, 3);
        return;
    case 4456:
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (uxRightClickFeatureRow("Base")) uxNext(4457, 0);
        return;
    case 4457:
        if (uxClick("Roll to End")) uxNext(4458, 3);
        return;
    case 4458: {
        if (st.rpc.busy() || st.rebuildsInFlight || !st.hasDocMesh) return;
        const auto bend = uxStatus(st.docMirror.featureStatus(), s.feature);
        const auto mass = uxMass(st);
        const double original = s.baseline["mass"].value("volume_mm3", 0.0);
        if (!uxCheck("feature_rollback_repaired", st.docMirror.tree() == s.baseline["tree"] &&
                     bend.is_object() && bend.value("ok", false) && !bend.value("rolled_back", true) &&
                     uxSolid(mass) && std::abs(mass.value("volume_mm3", 0.0) - original) < 1e-6,
                     {{"tree", st.docMirror.tree()}, {"bend", bend}, {"mass", mass}})) return;
        uxRegressionDone("feature_rollback", 4500); return;
    }

    case 4500: {
        if (!uxSheetFixture(st, SheetFixture::SeparateSphere)) return;
        const auto refused = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sm_flat_pattern"},
                {"name", "Flat-Pattern"}, {"params", nlohmann::json::object()}}}}
        }));
        if (!uxCheck("flatten_native_atomic_refusal", !refused.ok && refused.rejected &&
                     refused.unchanged && !refused.error_message.empty() &&
                     st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.revision() == s.baseline["revision"],
                     {{"error", refused.error_message}, {"candidate_status", refused.feature_status},
                      {"tree", st.docMirror.tree()}})) return;
        s.baseline["rejection"] = refused.error_message;
        st.ribbonTab = AppState::RT_SheetMetal;
        uxNext(4501, 8); return;
    }
    case 4501:
        if (!uxContext(st, "flatten_candidate_enabled", {{"sm_flat_pattern", true}})) return;
        if (!uxCheck("flatten_real_ribbon_control",
                     uxRibbonItem("sm_flat_pattern") &&
                     uxRibbonItem("sm_flat_pattern")->value("visible", false),
                     {{"item", uxRibbonItem("sm_flat_pattern") ? *uxRibbonItem("sm_flat_pattern")
                                                               : nlohmann::json()}})) return;
        uxNext(4502, 0); return;
    case 4502:
        if (uxClickItem("sm_flat_pattern", "##RibbonBar",
                        [&]() { return uxRibbonItem("sm_flat_pattern"); }))
            uxNext(4503, 3);
        return;
    case 4503: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        nlohmann::json feedback = nlohmann::json::array();
        const std::string reason = s.baseline.value("rejection", std::string());
        const auto expected = st.docMirror.tree().value("name", "") +
                              " — Cannot flatten: the active body is not sheet metal";
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts) {
                feedback.push_back(toast.msg);
                if (toast.level == ui::ToastLevel::Warn && toast.msg == expected)
                    found = true;
            }
        }
        const auto mass = uxMass(st);
        if (!uxCheck("flatten_rejection_visible_without_mutation",
                     found && st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.revision() == s.baseline["revision"] &&
                     st.docMirror.featureStatus() == s.baseline["status"] && st.hasDocMesh &&
                     mass.is_object() && std::abs(mass.value("volume_mm3", 0.0) -
                                                  s.baseline["mass"].value("volume_mm3", 0.0)) < 1e-6,
                     {{"feedback", feedback}, {"native_reason", reason}, {"tree", st.docMirror.tree()},
                      {"status", st.docMirror.featureStatus()}, {"mass", mass}})) return;
        shoot("flatten_rejection_feedback"); uxNext(4504); return;
    }
    case 4504:
        if (!uxSheetFixture(st, SheetFixture::LinkedBend)) return;
        st.ribbonTab = AppState::RT_SheetMetal;
        uxNext(4505, 8); return;
    case 4505:
        if (uxClickItem("sm_flat_pattern", "##RibbonBar",
                        [&]() { return uxRibbonItem("sm_flat_pattern"); }))
            uxNext(4506, 4);
        return;
    case 4506: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto& tree = st.docMirror.tree();
        if (!uxCheck("flatten_creates_one_pattern",
                     st.docMirror.revision() == s.baseline["revision"].get<int>() + 1 &&
                     tree.at("features").size() == s.baseline["tree"]["features"].size() + 1 &&
                     tree.at("features").back().value("type", "") == "sm_flat_pattern",
                     {{"tree", tree}})) return;
        if (!uxContext(st, "flat_sheet", {{"sm_flat_pattern", false}, {"sm_export_flat_dxf", true}}))
            return;
        s.baseline["flat"] = tree;
        s.baseline["flat_revision"] = st.docMirror.revision();
        uxNext(4507, 0); return;
    }
    case 4507:
        if (uxClickItem("sm_flat_pattern", "##RibbonBar",
                        [&]() { return uxRibbonItem("sm_flat_pattern"); }))
            uxNext(4508, 4);
        return;
    case 4508:
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (!uxCheck("flatten_second_click_unchanged",
                     st.docMirror.revision() == s.baseline["flat_revision"] &&
                     st.docMirror.tree() == s.baseline["flat"], {{"tree", st.docMirror.tree()}})) return;
        shoot("flatten_already_flat");
        uxNext(4509, 1); return;
    case 4509:
        if (uxRightClickFeatureRow("Flat-Pattern")) uxNext(4510, 0);
        return;
    case 4510:
        if (uxClick("Suppress")) uxNext(4511, 5);
        return;
    case 4511:
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (!uxContext(st, "folded_sheet", {{"sm_flat_pattern", true}, {"sm_export_flat_dxf", false}}))
            return;
        uxNext(4512, 0); return;
    case 4512:
        if (uxRightClickFeatureRow("Flat-Pattern [S]")) uxNext(4513, 0);
        return;
    case 4513:
        if (uxClick("Unsuppress")) uxNext(4514, 5);
        return;
    case 4514:
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (!uxContext(st, "unfolded_sheet", {{"sm_flat_pattern", false}, {"sm_export_flat_dxf", true}}))
            return;
        if (!uxCheck("flatten_restored_one_pattern", st.docMirror.tree() == s.baseline["flat"],
                     {{"tree", st.docMirror.tree()}})) return;
        uxRegressionDone("flatten_rejection", 4550); return;
    case 4550:
        if (!uxSheetFixture(st, SheetFixture::SeparateSphere)) return;
        st.ribbonTab = AppState::RT_Appearance;
        st.leftPaneTab = AppState::LP_FeatureManager;
        st.selectedFeatureId.clear();
        uxNext(4551, 8); return;
    case 4551:
        if (!uxContext(st, "ambiguous_appearance", {{"appr_color", false}, {"appr_mat_brass", false}}))
            return;
        uxNext(4552, 0); return;
    case 4552:
        if (uxClickFeatureRow("Separate sphere")) uxNext(4553, 3);
        return;
    case 4553:
        if (!uxCheck("appearance_selected_second_body", st.docBodyIds.size() == 2 &&
                     ui::appearanceBodyId(st) == 2,
                     {{"bodies", st.docBodyIds}, {"selected", st.selectedFeatureId},
                      {"target", ui::appearanceBodyId(st)}})) return;
        if (!uxContext(st, "single_appearance", {{"appr_color", true}, {"appr_mat_brass", true}}))
            return;
        uxNext(4554, 0); return;
    case 4554:
        if (uxClickItem("appr_mat_brass", "##RibbonBar",
                        [&]() { return uxRibbonItem("appr_mat_brass"); })) uxNext(4555, 5);
        return;
    case 4555: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto& tree = st.docMirror.tree();
        if (!uxCheck("appearance_preset_only_on_sphere",
                     tree.contains("appearances") && tree["appearances"].size() == 1 &&
                     tree["appearances"].contains("b2") &&
                     st.docMirror.revision() == s.baseline["revision"].get<int>() + 1,
                     {{"tree", tree}})) return;
        s.baseline["brass"] = tree;
        shoot("appearance_brass_sphere");
        uxNext(4556, 2); return;
    }
    case 4556:
    case 4560:
        if (uxClickItem("appr_color", "##RibbonBar",
                        [&]() { return uxRibbonItem("appr_color"); })) uxNext(s.step + 1, 4);
        return;
    case 4557:
    case 4561:
        if (uxClick("##aprs4")) uxNext(s.step + 1, 4);
        return;
    case 4558:
        if (!uxCheck("swatch_pending", st.docMirror.tree() == s.baseline["brass"] &&
                     st.docMirror.revision() == s.baseline["revision"].get<int>() + 1,
                     {{"tree", st.docMirror.tree()}})) return;
        if (uxClick("Cancel")) uxNext(4559, 4);
        return;
    case 4559:
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        if (!uxCheck("appearance_cancel_unchanged", st.docMirror.tree() == s.baseline["brass"] &&
                     st.docMirror.revision() == s.baseline["revision"].get<int>() + 1,
                     {{"tree", st.docMirror.tree()}})) return;
        uxNext(4560, 1); return;
    case 4562:
        if (uxClick("Apply")) uxNext(4563, 6);
        return;
    case 4563: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto& tree = st.docMirror.tree();
        const auto a = tree.value("appearances", nlohmann::json::object());
        if (!uxCheck("swatch_applied_only_on_sphere", a.size() == 1 && a.contains("b2") &&
                     a["b2"].contains("color") && a["b2"]["color"].size() == 3 &&
                     std::abs(a["b2"]["color"][0].get<double>() - 0.80) < 1e-5 &&
                     std::abs(a["b2"]["color"][1].get<double>() - 0.15) < 1e-5 &&
                     st.docMirror.revision() == s.baseline["revision"].get<int>() + 2,
                     {{"tree", tree}})) return;
        uxRegressionDone("appearance_body", 4600); return;
    }
    case 4600: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Assembly source")) return;
        const std::string path = (std::filesystem::absolute(s.dir) / "assembly_source.step+").string();
        if (!uxCheck("assembly_partial_source_saved", st.docMirror.save(st.worker, path, error),
                     {{"path", path}, {"error", error}})) return;
        if (!uxCheck("assembly_partial_new_assembly", st.docMirror.newAssembly(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(true);
        s.part = st.docMirror.docId();
        const auto valid = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", path}}}, {"fixed", true}}
        }));
        const std::string component = valid.id_map.is_object() ? valid.id_map.value("$0", std::string()) : "";
        const bool loaded = valid.ok && !valid.aicm_path.empty() && st.loadDocMesh(valid.aicm_path, error);
        if (!uxCheck("assembly_partial_valid_sibling", loaded && !component.empty(),
                     {{"component", component}, {"tree", valid.tree},
                      {"status", valid.feature_status}, {"error", valid.error_message}})) return;
        s.baseline = {{"component", component}, {"revision", st.docMirror.revision()}};
        const auto partial = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "asm_insert_component"}, {"source", {{"embedded", "missing-part"}}},
             {"name", "Unavailable component"}}
        }));
        const std::string missing = partial.id_map.is_object() ? partial.id_map.value("$0", std::string()) : "";
        const auto missingStatus = uxStatus(partial.feature_status, missing);
        nlohmann::json native;
        const bool listed = st.worker.call("doc_tree", {{"doc_id", s.part}}, native, error, 15000);
        if (!uxCheck("assembly_failed_component_is_committed",
                     partial.ok && !partial.rejected && !missing.empty() && missingStatus.is_object() &&
                     !missingStatus.value("ok", true) &&
                     partial.revision == s.baseline["revision"].get<int>() + 1 &&
                     st.docMirror.revision() == partial.revision && listed && native.is_object() &&
                     native.value("revision", -1) == partial.revision &&
                     native.value("tree", nlohmann::json()) == st.docMirror.tree() &&
                     st.docMirror.featureStatus() == partial.feature_status,
                     {{"missing", missing}, {"response_tree", partial.tree},
                      {"response_status", partial.feature_status}, {"native", native},
                      {"error", partial.error_message}})) return;
        s.baseline["embedded"] = missing;
        s.baseline["after_embedded"] = st.docMirror.revision();
        uxNext(4601, 3); return;
    }
    case 4601: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        std::string mesh;
        const std::string path = (std::filesystem::absolute(s.dir) / "no-such-component.step+").string();
        const bool queued = st.asmPanels && st.asmPanels->insertComponent(
            st, path, nullptr, mesh,
            [&s](ui::AsmPanels::InsertOutcome outcome, const std::string& detail) {
                s.baseline["insert_callback"] = {
                    {"ok", outcome == ui::AsmPanels::InsertOutcome::Success},
                    {"superseded", outcome == ui::AsmPanels::InsertOutcome::Superseded},
                    {"detail", detail}};
            }, s.part);
        if (!uxCheck("assembly_partial_real_ui_insert_queued", queued,
                     {{"path", path}, {"doc_id", s.part}})) return;
        uxNext(4602, 0); return;
    }
    case 4602: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        nlohmann::json active;
        const bool activated = st.worker.call("doc_activate", {{"doc_id", s.part}}, active, error, 60000);
        const auto callback = s.baseline.value("insert_callback", nlohmann::json::object());
        const auto rebuild = active.is_object() ? active.value("rebuild", nlohmann::json::object())
                                                : nlohmann::json::object();
        const auto components = rebuild.value("components", nlohmann::json::array());
        const auto bodies = active.is_object() && active.contains("tess") && active["tess"].is_object()
            ? active["tess"].value("bodies", nlohmann::json::array()) : nlohmann::json::array();
        if (!uxCheck("assembly_failed_ui_insert_adopted",
                     activated && callback.value("ok", false) && components.is_array() &&
                     components.size() == 3 && components[0].value("ok", false) &&
                     !components[1].value("ok", true) && !components[2].value("ok", true) &&
                     active.value("revision", -1) == st.docMirror.revision() &&
                     st.docMirror.revision() == s.baseline["after_embedded"].get<int>() + 1 &&
                     active.value("tree", nlohmann::json()) == st.docMirror.tree() &&
                     rebuild.value("feature_status", nlohmann::json()) == st.docMirror.featureStatus() &&
                     bodies.is_array() && bodies.size() == 1 && st.hasDocMesh,
                     {{"callback", callback}, {"native", active}, {"mirror_tree", st.docMirror.tree()},
                      {"mirror_status", st.docMirror.featureStatus()}, {"error", error}})) return;
        uxRegressionDone("assembly_failed_component", 4700); return;
    }
    case 4700: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Copy source")) return;
        const std::string source = (std::filesystem::absolute(s.dir) / "copy_source.step+").string();
        const std::string failed = (std::filesystem::absolute(s.dir) / "copy_failed_history.step+").string();
        if (!uxCheck("copy_source_saved", st.docMirror.save(st.worker, source, error),
                     {{"path", source}, {"error", error}}) || !uxWriteFailedHistory(source, failed)) return;
        if (!uxCheck("copy_failed_history_open", st.docMirror.open(st.worker, failed, error),
                     {{"path", failed}, {"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        if (!st.docMirror.lastOpenedAicm().empty())
            st.loadDocMesh(st.docMirror.lastOpenedAicm(), error);
        const auto broken = uxStatus(st.docMirror.featureStatus(), "fixture_broken");
        if (!uxCheck("copy_failed_history_native_status", uxFeature(st, s.box) && broken.is_object() &&
                     !broken.value("ok", true),
                     {{"tree", st.docMirror.tree()}, {"status", st.docMirror.featureStatus()}})) return;
        s.baseline = {{"tree", st.docMirror.tree()}, {"revision", st.docMirror.revision()},
                      {"status", st.docMirror.featureStatus()},
                      {"dirty", st.docTabs[st.activeTab].dirty}};
        st.selectedFeatureId = s.box;
        const bool copied = ui::featureCopySelection(st);
        nlohmann::json actual;
        const bool listed = st.worker.call("doc_tree", {{"doc_id", st.docMirror.docId()}}, actual, error, 15000);
        if (!uxCheck("copy_failed_history_preserves_bundle",
                     copied && st.clipboard.kind == AppState::Clipboard::Kind::Feature &&
                     st.clipboard.payloads.size() == 1 && st.clipboard.payloads[0].is_object() &&
                     st.clipboard.payloads[0].contains("root") &&
                     st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.featureStatus() == s.baseline["status"] &&
                     st.docMirror.revision() == s.baseline["revision"] &&
                     st.docTabs[st.activeTab].dirty == s.baseline["dirty"] &&
                     listed && actual.value("tree", nlohmann::json()) == s.baseline["tree"] &&
                     actual.value("revision", -1) == s.baseline["revision"],
                     {{"copied", copied}, {"payloads", st.clipboard.payloads},
                      {"native", actual}, {"status", st.docMirror.featureStatus()}, {"error", error}}))
            return;
        uxRegressionDone("copy_failed_history", 4800); return;
    }
    case 4800: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Copy race source")) return;
        const std::string path = (std::filesystem::absolute(s.dir) / "copy_race.step+").string();
        if (!uxCheck("copy_race_saved", st.docMirror.save(st.worker, path, error),
                     {{"path", path}, {"error", error}})) return;
        s.part = st.docMirror.docId();
        s.baseline = {{"revision", st.docMirror.revision()}, {"tree", st.docMirror.tree()},
                      {"status", st.docMirror.featureStatus()},
                      {"dirty", st.docTabs[st.activeTab].dirty}};
        st.docMirror.applyOpsAsync(st.rpc, st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", s.box}, {"params", {{"length", 42.0}}}}
        }), [&st, &s](const core::OpsResponse& result, bool currentResponse) {
            s.baseline["async"] = {{"current", currentResponse}, {"ok", result.ok},
                                    {"revision", result.revision}, {"mesh", result.aicm_path},
                                    {"error", result.error_message}};
            if (currentResponse && result.ok && st.isActiveMirrorDoc() && !result.aicm_path.empty())
                st.loadDocMeshAsync(result.aicm_path);
        });
        nlohmann::json native;
        bool committed = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            if (!st.worker.call("doc_tree", {{"doc_id", s.part}}, native, error, 15000)) break;
            const auto tree = native.value("tree", nlohmann::json::object());
            if (native.value("revision", -1) == s.baseline["revision"].get<int>() + 1 &&
                tree.is_object() && tree.contains("features") && tree["features"].is_array()) {
                for (const auto& feature : tree["features"])
                    if (feature.is_object() && feature.value("id", "") == s.box &&
                        std::abs(uxNumber(feature.value("params", nlohmann::json::object())
                                          .value("length", nlohmann::json())) - 42.0) < 1e-6)
                        committed = true;
            }
            if (!committed) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (!committed && std::chrono::steady_clock::now() < deadline);
        if (!uxCheck("copy_race_real_edit_committed_before_callback",
                     committed && st.docMirror.revision() == s.baseline["revision"] &&
                     !s.baseline.contains("async"),
                     {{"native", native}, {"mirror_revision", st.docMirror.revision()},
                      {"error", error}})) return;
        st.selectedFeatureId = s.box;
        const bool copied = ui::featureCopySelection(st);
        s.baseline["copy_result"] = copied;
        s.baseline["resynced_revision"] = st.docMirror.revision();
        const auto* resyncedFeature = uxFeature(st, s.box);
        if (!uxCheck("copy_race_tree_only_resync", st.docMirror.revision() ==
                     s.baseline["revision"].get<int>() + 1 &&
                     resyncedFeature && std::abs(uxNumber(resyncedFeature->value("params", nlohmann::json::object())
                                      .value("length", nlohmann::json())) - 42.0) < 1e-6,
                     {{"copy_result", copied}, {"native", native}, {"tree", st.docMirror.tree()}})) return;
        uxNext(4801, 0); return;
    }
    case 4801: {
        if (st.rpc.busy() || !s.baseline.contains("async")) return;
        const auto async = s.baseline["async"];
        bool geometryCurrent = false;
        nlohmann::json boxes = nlohmann::json::array();
        for (const auto& item : st.bodyBBoxCache) {
            const auto& box = item.second;
            boxes.push_back({{"body", item.first}, {"bounds", box}});
            geometryCurrent = geometryCurrent || std::abs((box[3] - box[0]) - 42.0f) < 0.02f;
        }
        if (!geometryCurrent && pipingNow() - s.stepStart < 3.0) return;
        const auto mass = uxMass(st);
        if (!uxCheck("copy_race_adopts_current_geometry_and_status",
                     async.value("ok", false) && async.value("current", false) &&
                     async.value("revision", -1) == st.docMirror.revision() &&
                     st.docMirror.featureStatusCurrent() && st.docMirror.solidPresenceKnown() &&
                     st.docMirror.hasSolidBody() && st.hasDocMesh && geometryCurrent && uxSolid(mass) &&
                     st.docTabs[st.activeTab].dirty,
                     {{"async", async}, {"tree", st.docMirror.tree()},
                      {"status", st.docMirror.featureStatus()}, {"bbox", boxes}, {"mass", mass},
                      {"dirty", st.docTabs[st.activeTab].dirty}, {"before", s.baseline}})) return;
        uxRegressionDone("copy_resync_race", 4900); return;
    }
    case 4900: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Background destination")) return;
        s.partTab = st.activeTab;
        s.background = {{"doc_id", st.docMirror.docId()}, {"tree", st.docMirror.tree()},
                        {"revision", st.docMirror.revision()}, {"status", st.docMirror.featureStatus()},
                        {"switched", false}};
        if (!uxSheetFixture(st, SheetFixture::SuppressedBend)) return;
        const auto refused = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "set_suppressed"}, {"id", s.feature}, {"value", false}}
        }));
        if (!uxCheck("obsolete_rejection_native_fixture", !refused.ok && refused.rejected &&
                     refused.unchanged && !refused.error_message.empty(),
                     {{"error", refused.error_message}, {"candidate_status", refused.feature_status}}))
            return;
        s.background["reason"] = refused.error_message;
        int logs = 0;
        {
            std::lock_guard<std::mutex> lock(st.logMtx);
            for (const auto& line : st.log)
                if (line.find("[err] unsuppress:") != std::string::npos &&
                    line.find(refused.error_message) != std::string::npos) ++logs;
        }
        s.background["existing_error_logs"] = logs;
        st.selectedFeatureId = s.feature;
        st.treeScrollToSelection = true;
        st.leftPaneTab = AppState::LP_FeatureManager;
        uxNext(4901, 8); return;
    }
    case 4901:
        if (uxRightClickFeatureRow("Bend [S]")) uxNext(4902, 0);
        return;
    case 4902:
        if (uxClick("Unsuppress")) uxNext(4903, 0);
        return;
    case 4903: {
        if (!s.background.value("switched", false) || st.rpc.busy() || st.rebuildsInFlight) return;
        int logs = 0;
        const std::string reason = s.background.value("reason", std::string());
        {
            std::lock_guard<std::mutex> lock(st.logMtx);
            for (const auto& line : st.log)
                if (line.find("[err] unsuppress:") != std::string::npos &&
                    line.find(reason) != std::string::npos) ++logs;
        }
        bool expectedGeometry = false;
        nlohmann::json boxes = nlohmann::json::array();
        for (const auto& item : st.bodyBBoxCache) {
            boxes.push_back({{"body", item.first}, {"bounds", item.second}});
            expectedGeometry = expectedGeometry || std::abs((item.second[3] - item.second[0]) - 40.0f) < 0.02f;
        }
        if (!expectedGeometry && pipingNow() - s.stepStart < 3.0) return;
        const auto mass = uxMass(st);
        if (!uxCheck("obsolete_rejection_does_not_touch_destination",
                     st.activeTab == s.partTab && st.docMirror.docId() == s.background["doc_id"] &&
                     st.docMirror.revision() == s.background["revision"] &&
                     st.docMirror.tree() == s.background["tree"] &&
                     st.docMirror.featureStatus() == s.background["status"] &&
                     logs == s.background["existing_error_logs"] && st.hasDocMesh &&
                     expectedGeometry && uxSolid(mass),
                     {{"destination", s.background}, {"tree", st.docMirror.tree()},
                      {"status", st.docMirror.featureStatus()}, {"bbox", boxes}, {"mass", mass},
                      {"matching_error_logs", logs}})) return;
        uxRegressionDone("obsolete_rejection", 5000); return;
    }
    default:
        workspace();
    }
}

void UxQualityFrame::workspace() {
    auto& st = app;
    auto& s = shot;
    std::string error;
    switch (s.step) {
    case 5000: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Electronics;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        st.suppressToasts = false;
        nlohmann::json a, b;
        const bool createdA = st.worker.call("ecad_design",
            {{"request", "RC low-pass filter with 1000 Hz cutoff"}, {"name", "Origin A"}},
            a, error, 60000);
        const bool createdB = st.worker.call("ecad_new", {{"kind", "sch"}}, b, error, 15000);
        if (!uxCheck("ecad_origin_real_schematics", createdA && createdB && a.is_object() && b.is_object() &&
                     !a.contains("code") && !b.contains("code") &&
                     !a.value("doc_id", std::string()).empty() &&
                     !b.value("doc_id", std::string()).empty() && a["doc_id"] != b["doc_id"],
                     {{"a", a}, {"b", b}, {"error", error}})) return;
        const std::string aId = a.value("doc_id", std::string());
        const std::string bId = b.value("doc_id", std::string());
        nlohmann::json study = {{"analyses", {{{"type", "tran"}, {"tstep", 5e-5}, {"tstop", 5e-3}}}}};
        nlohmann::json aControl, bControl;
        const bool ranA = st.worker.call("ecad_simulate", {{"doc_id", aId}, {"study", study}},
                                         aControl, error, 60000);
        const bool ranB = st.worker.call("ecad_simulate", {{"doc_id", bId}, {"study", study}},
                                         bControl, error, 60000);
        if (!uxCheck("ecad_origin_distinct_native_controls", ranA && ranB && aControl.is_object() &&
                     aControl.value("ok", false) && bControl.is_object() &&
                     !bControl.value("ok", true) &&
                     bControl.value("error", std::string()).find("no simulatable devices") != std::string::npos,
                     {{"a", aControl}, {"b", bControl}, {"error", error}})) return;
        s.baseline = {{"a_id", aId}, {"b_id", bId}, {"a_control", aControl}, {"b_control", bControl}};
        st.addEcadTab("sch", aId, a.value("revision", 0), "Origin A");
        s.partTab = st.activeTab;
        st.addEcadTab("sch", bId, b.value("revision", 0), "Origin B");
        s.baseline["b_tab"] = st.activeTab;
        st.switchToTab(s.partTab);
        st.ecadSimAnalysis = 0;
        uxNext(5001, 8); return;
    }
    case 5001:
        if (st.rpc.busy()) return;
        if (!uxCheck("ecad_origin_a_active", st.activeTab == s.partTab &&
                     st.ecadDocId == s.baseline["a_id"],
                     {{"active", st.ecadDocId}, {"a", s.baseline["a_id"]}})) return;
        if (uxClickRail("##ecad_tabstrip", "ecadM")) uxNext(5002, 4);
        return;
    case 5002: {
        const auto* button = shotItem("Simulate", true, "##ecad_body");
        if (!button) { shotScrollTo("Simulate", "##ecad_body", true); return; }
        int starts = 0, wrong = 0;
        {
            std::lock_guard<std::mutex> lock(st.logMtx);
            for (const auto& line : st.log) {
                if (line.find("[ecad] simulate ") != std::string::npos &&
                    line.find(" started (") != std::string::npos) ++starts;
                if (line.find("[err] [ecad] simulate ") != std::string::npos &&
                    line.find("no simulatable devices") != std::string::npos) ++wrong;
            }
        }
        s.baseline["starts_before"] = starts;
        s.baseline["wrong_before"] = wrong;
        shoot("ecad_origin_a_panel"); uxNext(5003, 0); return;
    }
    case 5003: {
        if (s.input.phase == 3 && !s.baseline.value("switched", false)) {
            // The panel's release has run; switch before the next frame consumes
            // a deferred ecadSimGo. A correctly ordered handler may already have
            // launched A, which is equally observable through the real result/log.
            s.baseline["pending_before_switch"] = st.ecadSimGo;
            s.baseline["status_before_switch"] = st.status;
            st.switchToTab(s.baseline["b_tab"].get<int>());
            s.baseline["switched"] = true;
        }
        if (uxClick("Simulate", "##ecad_body")) uxNext(5004, 0);
        return;
    }
    case 5004: {
        if (st.rpc.busy()) return;
        int starts = 0, wrong = 0;
        nlohmann::json logs = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(st.logMtx);
            for (const auto& line : st.log) {
                if (line.find("[ecad] simulate ") != std::string::npos &&
                    line.find(" started (") != std::string::npos) ++starts;
                if (line.find("[err] [ecad] simulate ") != std::string::npos &&
                    line.find("no simulatable devices") != std::string::npos) ++wrong;
                if (line.find("[ecad]") != std::string::npos) logs.push_back(line);
            }
        }
        if (!uxCheck("ecad_panel_action_preserves_origin",
                     s.baseline.value("switched", false) &&
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.ecadDocId == s.baseline["b_id"] &&
                     starts > s.baseline["starts_before"].get<int>() &&
                     wrong == s.baseline["wrong_before"].get<int>(),
                     {{"fixture", s.baseline}, {"logs", logs}, {"status", st.status},
                      {"active_doc", st.ecadDocId}, {"results", st.ecadSimResults}})) return;
        uxRegressionDone("ecad_queued_origin", 5100); return;
    }
    case 5100: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Parked A")) return;
        s.partTab = st.activeTab;
        s.part = st.docMirror.docId();
        s.feature = s.box;
        const std::string path = (std::filesystem::absolute(s.dir) / "parked_a.step+").string();
        if (!uxCheck("parked_a_saved", st.docMirror.save(st.worker, path, error),
                     {{"path", path}, {"error", error}})) return;
        st.markSaved(st.docMirror.docId(), st.docMirror.revision(), path);
        const int revision = st.docMirror.revision();
        nlohmann::json schematic;
        const bool created = st.worker.call("ecad_new", {{"kind", "sch"}}, schematic, error, 15000);
        if (!uxCheck("parked_b_real_schematic", created && schematic.is_object() &&
                     !schematic.contains("code") && !schematic.value("doc_id", std::string()).empty(),
                     {{"response", schematic}, {"error", error}})) return;
        s.baseline = {{"a_id", s.part}, {"a_revision", revision},
                      {"b_id", schematic["doc_id"]}, {"a_dirty_before", st.docTabs[s.partTab].dirty}};
        st.addEcadTab("sch", schematic.value("doc_id", std::string()),
                      schematic.value("revision", 0), "Parked B schematic");
        s.baseline["b_tab"] = st.activeTab;
        st.switchToTab(s.partTab);
        uxNext(5101, 8); return;
    }
    case 5101: {
        if (st.rpc.busy()) return;
        bool oldGeometry = false;
        nlohmann::json boxes = nlohmann::json::array();
        for (const auto& item : st.bodyBBoxCache) {
            boxes.push_back({{"body", item.first}, {"bounds", item.second}});
            oldGeometry = oldGeometry || std::abs((item.second[3] - item.second[0]) - 40.0f) < 0.02f;
        }
        if (!uxCheck("parked_a_original_mesh", st.activeTab == s.partTab &&
                     st.docMirror.docId() == s.part && !st.docTabs[s.partTab].dirty &&
                     st.hasDocMesh && oldGeometry,
                     {{"tree", st.docMirror.tree()}, {"bbox", boxes},
                      {"dirty", st.docTabs[s.partTab].dirty}})) return;
        shoot("parked_a_before"); uxNext(5102, 0); return;
    }
    case 5102:
        st.docMirror.applyOpsAsync(st.rpc, st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", s.box}, {"params", {{"length", 42.0}}}}
        }), [&st, &s](const core::OpsResponse& result, bool current) {
            s.baseline["callback"] = {{"ok", result.ok}, {"current", current},
                                      {"revision", result.revision}, {"mesh", result.aicm_path},
                                      {"error", result.error_message}};
            if (current && result.ok && st.isActiveMirrorDoc() && !result.aicm_path.empty())
                st.loadDocMeshAsync(result.aicm_path);
        });
        st.switchToTab(s.baseline["b_tab"].get<int>());
        s.baseline["b_mesh_gen"] = st.meshGen();
        s.baseline["b_visible"] = st.bodyVisible;
        s.baseline["b_show_viewport"] = st.showViewport;
        s.baseline["b_dirty"] = st.docTabs[st.activeTab].dirty;
        if (!uxCheck("parked_switch_precedes_real_callback",
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.activeWorkspace == AppState::Workspace::Electronics &&
                     st.ecadDocId == s.baseline["b_id"] && st.docMirror.docId() == s.part &&
                     !s.baseline.contains("callback"),
                     {{"active_tab", st.activeTab}, {"ecad_doc", st.ecadDocId},
                      {"mirror_doc", st.docMirror.docId()}, {"fixture", s.baseline}})) return;
        shoot("parked_b_before_callback"); uxNext(5103, 0); return;
    case 5103: {
        if (st.rpc.busy() || !s.baseline.contains("callback")) return;
        const auto& tab = st.docTabs[s.partTab];
        const auto* session = tab.session.get();
        const bool cachedGeometry = session && uxCachedMeshWidth(session->cachedDocMesh, 42.0f);
        if (!cachedGeometry && pipingNow() - s.stepStart < 3.0) return;
        const auto snap = session ? session->cachedMirror : core::DocMirrorSnapshot{};
        const auto tree = snap.valid() ? snap.tree() : nlohmann::json::object();
        double length = std::numeric_limits<double>::quiet_NaN();
        if (tree.is_object() && tree.contains("features") && tree["features"].is_array())
            for (const auto& feature : tree["features"])
                if (feature.is_object() && feature.value("id", "") == s.box)
                    length = uxNumber(feature.value("params", nlohmann::json::object())
                                      .value("length", nlohmann::json()));
        const auto callback = s.baseline["callback"];
        if (!uxCheck("parked_mutation_updates_hidden_a_without_stealing_b",
                     callback.value("ok", false) && session && snap.valid() &&
                     snap.docId == s.part && snap.revision == s.baseline["a_revision"].get<int>() + 1 &&
                     session->cachedRevision == snap.revision && std::abs(length - 42.0) < 1e-6 &&
                     !session->cachedAicmPath.empty() && cachedGeometry && tab.dirty &&
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.activeWorkspace == AppState::Workspace::Electronics &&
                     st.ecadDocId == s.baseline["b_id"] &&
                     st.docTabs[st.activeTab].dirty == s.baseline["b_dirty"] &&
                     st.showViewport == s.baseline["b_show_viewport"] &&
                     st.bodyVisible == s.baseline["b_visible"].get<std::vector<uint8_t>>() &&
                     st.meshGen() == s.baseline["b_mesh_gen"].get<uint64_t>(),
                     {{"callback", callback}, {"parked_tree", tree},
                      {"parked_revision", snap.revision}, {"parked_dirty", tab.dirty},
                      {"cached_geometry_current", cachedGeometry},
                      {"active_tab", st.activeTab}, {"active_ecad", st.ecadDocId},
                      {"mesh_gen", st.meshGen()}, {"fixture", s.baseline}})) return;
        shoot("parked_b_after_callback"); uxNext(5104, 0); return;
    }
    case 5104:
        st.switchToTab(s.partTab);
        uxNext(5105, 8); return;
    case 5105: {
        if (st.rpc.busy()) return;
        bool currentGeometry = false;
        nlohmann::json boxes = nlohmann::json::array();
        for (const auto& item : st.bodyBBoxCache) {
            boxes.push_back({{"body", item.first}, {"bounds", item.second}});
            currentGeometry = currentGeometry || std::abs((item.second[3] - item.second[0]) - 42.0f) < 0.02f;
        }
        if (!currentGeometry && pipingNow() - s.stepStart < 3.0) return;
        const auto mass = uxMass(st);
        if (!uxCheck("parked_return_restores_updated_geometry",
                     st.activeTab == s.partTab && st.docMirror.docId() == s.part &&
                     st.docMirror.revision() == s.baseline["a_revision"].get<int>() + 1 &&
                     st.docTabs[s.partTab].dirty && st.hasDocMesh && currentGeometry &&
                     uxSolid(mass) && std::abs(mass.value("volume_mm3", 0.0) - 25200.0) < 0.01,
                     {{"tree", st.docMirror.tree()}, {"bbox", boxes}, {"mass", mass},
                      {"active_tab", st.activeTab}, {"fixture", s.baseline}})) return;
        uxRegressionDone("parked_mutation", 5200); return;
    }
    case 5200: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Mechanical A")) return;
        s.partTab = st.activeTab;
        s.part = st.docMirror.docId();
        s.feature = s.box;
        const std::string aPath = (std::filesystem::absolute(s.dir) / "parked_mechanical_a.step+").string();
        if (!uxCheck("parked_mechanical_a_saved", st.docMirror.save(st.worker, aPath, error),
                     {{"error", error}})) return;
        st.markSaved(st.docMirror.docId(), st.docMirror.revision(), aPath);
        const int aRevision = st.docMirror.revision();
        if (!uxNewBox(st, "Mechanical B")) return;
        const std::string bFeature = s.box;
        const auto edited = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", bFeature},
             {"params", {{"length", 30.0}, {"width", 20.0}, {"height", 10.0}}}}
        }));
        const std::string bPath = (std::filesystem::absolute(s.dir) / "parked_mechanical_b.step+").string();
        const bool loaded = edited.ok && !edited.aicm_path.empty() &&
                            st.loadDocMesh(edited.aicm_path, error);
        const bool saved = loaded && st.docMirror.save(st.worker, bPath, error);
        if (!uxCheck("parked_mechanical_b_fixture", saved, {{"status", edited.feature_status},
                     {"error", edited.error_message}, {"detail", error}})) return;
        st.markSaved(st.docMirror.docId(), st.docMirror.revision(), bPath);
        s.baseline = {{"a_id", s.part}, {"a_feature", s.feature}, {"a_revision", aRevision},
                      {"b_id", st.docMirror.docId()}, {"b_feature", bFeature}, {"b_tab", st.activeTab},
                      {"b_tree", st.docMirror.tree()}, {"b_revision", st.docMirror.revision()},
                      {"b_status", st.docMirror.featureStatus()}};
        st.leftPaneTab = AppState::LP_FeatureManager;
        uxNext(5201, 8); return;
    }
    case 5201:
        if (uxClickFeatureRow("Mechanical B")) uxNext(5202, 0);
        return;
    case 5202:
        if (!uxCheck("parked_mechanical_b_real_selection",
                     st.selectedFeatureId == s.baseline["b_feature"],
                     {{"selected", st.selectedFeatureId}, {"feature", s.baseline["b_feature"]}})) return;
        st.switchToTab(s.partTab);
        uxNext(5203, 8); return;
    case 5203: {
        if (st.rpc.busy()) return;
        bool oldGeometry = false;
        for (const auto& item : st.bodyBBoxCache)
            oldGeometry = oldGeometry || std::abs((item.second[3] - item.second[0]) - 40.0f) < 0.02f;
        if (!uxCheck("parked_mechanical_a_original", st.activeTab == s.partTab &&
                     st.docMirror.docId() == s.part && oldGeometry && !st.docTabs[s.partTab].dirty,
                     {{"tree", st.docMirror.tree()}, {"dirty", st.docTabs[s.partTab].dirty}})) return;
        const std::string aFeature = s.baseline.value("a_feature", std::string());
        st.docMirror.applyOpsAsync(st.rpc, st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", aFeature}, {"params", {{"length", 42.0}}}}
        }), [&st, &s](const core::OpsResponse& result, bool current) {
            s.baseline["callback"] = {{"ok", result.ok}, {"current", current},
                                      {"revision", result.revision}, {"mesh", result.aicm_path},
                                      {"error", result.error_message}};
            if (current && result.ok && st.isActiveMirrorDoc() && !result.aicm_path.empty())
                st.loadDocMeshAsync(result.aicm_path);
        });
        st.switchToTab(s.baseline["b_tab"].get<int>());
        s.baseline["b_mesh_gen"] = st.meshGen();
        s.baseline["b_visible"] = st.bodyVisible;
        bool bGeometry = false;
        for (const auto& item : st.bodyBBoxCache)
            bGeometry = bGeometry || std::abs((item.second[3] - item.second[0]) - 30.0f) < 0.02f;
        if (!uxCheck("parked_mechanical_b_warm_before_callback",
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.docMirror.docId() == s.baseline["b_id"] && bGeometry &&
                     st.selectedFeatureId == s.baseline["b_feature"] && !s.baseline.contains("callback"),
                     {{"tree", st.docMirror.tree()}, {"selection", st.selectedFeatureId},
                      {"fixture", s.baseline}})) return;
        shoot("parked_mechanical_b_before_callback"); uxNext(5204, 0); return;
    }
    case 5204: {
        if (st.rpc.busy() || !s.baseline.contains("callback")) return;
        const auto& tab = st.docTabs[s.partTab];
        const auto* session = tab.session.get();
        const bool cachedGeometry = session && uxCachedMeshWidth(session->cachedDocMesh, 42.0f);
        if (!cachedGeometry && pipingNow() - s.stepStart < 3.0) return;
        const auto snap = session ? session->cachedMirror : core::DocMirrorSnapshot{};
        const auto tree = snap.valid() ? snap.tree() : nlohmann::json::object();
        double length = std::numeric_limits<double>::quiet_NaN();
        if (tree.is_object() && tree.contains("features") && tree["features"].is_array())
            for (const auto& feature : tree["features"])
                if (feature.is_object() && feature.value("id", "") == s.baseline["a_feature"])
                    length = uxNumber(feature.value("params", nlohmann::json::object())
                                      .value("length", nlohmann::json()));
        bool bGeometry = false;
        nlohmann::json boxes = nlohmann::json::array();
        for (const auto& item : st.bodyBBoxCache) {
            boxes.push_back({{"body", item.first}, {"bounds", item.second}});
            bGeometry = bGeometry || std::abs((item.second[3] - item.second[0]) - 30.0f) < 0.02f;
        }
        const auto callback = s.baseline["callback"];
        if (!uxCheck("parked_mechanical_a_cached_b_unchanged",
                     callback.value("ok", false) && session && snap.valid() &&
                     snap.docId == s.part && snap.revision == s.baseline["a_revision"].get<int>() + 1 &&
                     session->cachedRevision == snap.revision && std::abs(length - 42.0) < 1e-6 &&
                     !session->cachedAicmPath.empty() && cachedGeometry && tab.dirty &&
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.docMirror.docId() == s.baseline["b_id"] &&
                     st.docMirror.revision() == s.baseline["b_revision"] &&
                     st.docMirror.tree() == s.baseline["b_tree"] &&
                     st.docMirror.featureStatus() == s.baseline["b_status"] &&
                     st.selectedFeatureId == s.baseline["b_feature"] && bGeometry &&
                     st.bodyVisible == s.baseline["b_visible"].get<std::vector<uint8_t>>() &&
                     st.meshGen() == s.baseline["b_mesh_gen"].get<uint64_t>(),
                     {{"callback", callback}, {"parked_tree", tree}, {"parked_revision", snap.revision},
                      {"cached_geometry_current", cachedGeometry}, {"b_tree", st.docMirror.tree()},
                      {"b_selection", st.selectedFeatureId}, {"b_bbox", boxes}, {"fixture", s.baseline}}))
            return;
        shoot("parked_mechanical_b_after_callback"); uxNext(5205, 0); return;
    }
    case 5205:
        st.switchToTab(s.partTab);
        s.baseline["return_without_rpc"] = !st.rpc.busy();
        uxNext(5206, 8); return;
    case 5206: {
        if (st.rpc.busy()) return;
        bool geometry = false;
        nlohmann::json boxes = nlohmann::json::array();
        for (const auto& item : st.bodyBBoxCache) {
            boxes.push_back({{"body", item.first}, {"bounds", item.second}});
            geometry = geometry || std::abs((item.second[3] - item.second[0]) - 42.0f) < 0.02f;
        }
        if (!geometry && pipingNow() - s.stepStart < 3.0) return;
        const auto mass = uxMass(st);
        if (!uxCheck("parked_mechanical_return_uses_updated_cache",
                     s.baseline.value("return_without_rpc", false) && st.activeTab == s.partTab &&
                     st.docMirror.docId() == s.part &&
                     st.docMirror.revision() == s.baseline["a_revision"].get<int>() + 1 &&
                     st.docTabs[s.partTab].dirty && geometry && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) - 25200.0) < 0.01,
                     {{"tree", st.docMirror.tree()}, {"bbox", boxes}, {"mass", mass},
                      {"fixture", s.baseline}})) return;
        uxNext(5210, 0); return;
    }
    case 5210:
        st.switchToTab(s.baseline["b_tab"].get<int>());
        uxNext(5211, 8); return;
    case 5211: {
        if (st.rpc.busy()) return;
        const auto blend = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Parked draft fillet"},
                {"params", {{"type", "constant"}, {"radius", 2.0}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}}
        }));
        s.secondary = blend.id_map.is_object() ? blend.id_map.value("$0", std::string()) : "";
        const auto status = uxStatus(blend.feature_status, s.secondary);
        const bool loaded = blend.ok && !blend.aicm_path.empty() &&
                            st.loadDocMesh(blend.aicm_path, error);
        const auto mass = uxMass(st);
        if (!uxCheck("parked_pm_b_fixture",
                     loaded && !s.secondary.empty() && status.is_object() && status.value("ok", false) &&
                     uxSolid(mass) && mass.value("volume_mm3", 0.0) < 6000.0 &&
                     st.docTabs[st.activeTab].dirty,
                     {{"tree", st.docMirror.tree()}, {"status", status}, {"mass", mass},
                      {"error", blend.error_message}, {"mesh_error", error}})) return;
        uxNext(5212); return;
    }
    case 5212:
        // B's box was selected by the earlier real tree click and restored on this tab.
        // A second click on that same row would be a real deselect.
        if (!uxCheck("parked_pm_b_restored_selection",
                     st.selectedFeatureId == s.baseline["b_feature"],
                     {{"selection", st.selectedFeatureId}, {"feature", s.baseline["b_feature"]}})) return;
        uxNext(52121, 0); return;
    case 52121:
        if (uxRightClickFeatureRow("Parked draft fillet")) uxNext(52122, 0);
        return;
    case 52122:
        if (uxClick("Edit", "##Popup_")) uxNext(5213, 0);
        return;
    case 5213:
        if (!uxCheck("parked_pm_b_open",
                     st.selectedFeatureId == s.baseline["b_feature"] &&
                     pm()->active() && pm()->activeFormType() == "fillet" &&
                     pm()->targetId() == s.secondary,
                     {{"selection", st.selectedFeatureId}, {"fixture_fillet", s.secondary},
                      {"form", pm()->activeFormType()}, {"target", pm()->targetId()}})) return;
        uxNext(5214); return;
    case 5214:
        if (!idle()) return;
        if (uxTypeDim("fillet", "radius", "not-a-dimension", true)) uxNext(5215, 0);
        return;
    case 5215:
        if (s.input.key(ImGuiKey_Enter)) uxNext(52151, 0);
        return;
    case 52151:
        if (uxFieldClick("fillet", "radius", "##dim")) uxNext(5216, 0);
        return;
    case 5216:
        if (!uxTypedDimension("fillet", "radius", "not-a-dimension", false)) return;
        if (!uxCheck("parked_pm_b_invalid_draft",
                     pm()->active() && pm()->activeFormType() == "fillet" &&
                     pm()->targetId() == s.secondary && pm()->previewError().empty() &&
                     uxInlineError() && st.docTabs[st.activeTab].dirty &&
                     st.selectedFeatureId == s.baseline["b_feature"],
                     {{"form", pm()->activeFormType()}, {"target", pm()->targetId()},
                      {"tree", st.docMirror.tree()}, {"items", ui::audit::observedItems()}})) return;
        s.background = {{"b_tree", st.docMirror.tree()}, {"b_status", st.docMirror.featureStatus()},
                        {"b_revision", st.docMirror.revision()}, {"b_dirty", st.docTabs[st.activeTab].dirty},
                        {"b_selection", st.selectedFeatureId}, {"b_bounds", uxVisibleBounds(st)},
                        {"b_visibility", st.bodyVisible}, {"b_target", pm()->targetId()},
                        {"b_pm", static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pm()))},
                        {"barrier", nullptr}};
        st.switchToTab(s.partTab);
        uxNext(5217, 8); return;
    case 5217:
        if (st.rpc.busy()) return;
        if (!uxCheck("parked_pm_a_origin", st.docMirror.docId() == s.part &&
                     uxFeature(st, s.feature),
                     {{"tree", st.docMirror.tree()}, {"feature", s.feature}})) return;
        uxNext(52171, 0); return;
    case 52171:
        if (uxRightClickFeatureRow("Mechanical A")) uxNext(52172, 0);
        return;
    case 52172:
        if (uxClick("Edit", "##Popup_")) uxNext(52173, 0);
        return;
    case 52173:
        if (!uxCheck("parked_pm_a_open",
                     st.docMirror.docId() == s.part && pm()->active() &&
                     pm()->activeFormType() == "box" && pm()->targetId() == s.feature,
                     {{"tree", st.docMirror.tree()}, {"feature", s.feature},
                      {"form", pm()->activeFormType()}, {"target", pm()->targetId()}})) return;
        uxNext(5218); return;
    case 5218:
        if (!idle()) return;
        if (uxTypeDim("box", "length", "48mm", true)) {
            s.background["a_revision"] = st.docMirror.revision();
            st.rpc.callCoalesced("doc_tree", {{"doc_id", s.part}},
                [&s](const core::RpcResult& result) {
                    s.background["barrier"] = {{"ok", result.ok}, {"result", result.result},
                                                {"error", result.err}};
                }, "uxquality-parked-pm-barrier", 15000, 12000);
            uxNext(5219, 0);
        }
        return;
    case 5219:
        if (clickOk()) uxNext(5220, 0);
        return;
    case 5220:
        if (!uxCheck("parked_pm_a_real_apply_queued",
                     pm()->active() && pm()->acceptPending() && st.rebuildsInFlight > 0 &&
                     st.rpc.interactionBusy() && s.background["barrier"].is_null() &&
                     st.docMirror.revision() == s.background["a_revision"],
                     {{"accept_pending", pm()->acceptPending()}, {"rebuilds_queued", st.rebuildsInFlight},
                      {"fixture", s.background}})) return;
        st.switchToTab(s.baseline["b_tab"].get<int>());
        uxNext(5221, 4); return;
    case 5221:
        if (uxFieldClick("fillet", "radius", "##dim")) uxNext(5222, 0);
        return;
    case 5222:
        if (!uxTypedDimension("fillet", "radius", "not-a-dimension", false)) return;
        if (!uxCheck("parked_pm_b_restored_before_a_callback",
                     s.background["barrier"].is_null() && st.rebuildsInFlight > 0 &&
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.docMirror.docId() == s.baseline["b_id"] &&
                     st.docMirror.revision() == s.background["b_revision"] &&
                     st.docMirror.tree() == s.background["b_tree"] &&
                     st.docMirror.featureStatus() == s.background["b_status"] &&
                     st.docTabs[st.activeTab].dirty == s.background["b_dirty"] &&
                     st.selectedFeatureId == s.background["b_selection"] &&
                     st.hasDocMesh && uxVisibleBounds(st) == s.background["b_bounds"] &&
                     st.bodyVisible == s.background["b_visibility"].get<std::vector<uint8_t>>() &&
                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pm())) ==
                         s.background["b_pm"].get<uint64_t>() &&
                     pm()->active() && pm()->activeFormType() == "fillet" &&
                     pm()->targetId() == s.background["b_target"].get<std::string>() &&
                     pm()->previewError().empty() && uxInlineError(),
                     {{"fixture", s.background}, {"tree", st.docMirror.tree()},
                      {"bounds", uxVisibleBounds(st)}, {"items", ui::audit::observedItems()}})) return;
        s.background["b_mesh_gen"] = st.meshGen();
        uxNext(5223, 0); return;
    case 5223: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const double now = pipingNow();
        // The 12-second FIFO barrier precedes this response; start the prewarm deadline
        // only after the callback drained and its background mesh parse was scheduled.
        if (!s.background.contains("cache_wait_started")) s.background["cache_wait_started"] = now;
        const auto& tab = st.docTabs[s.partTab];
        const auto* session = tab.session.get();
        const auto snap = session ? session->cachedMirror : core::DocMirrorSnapshot{};
        const bool cachedGeometry = session && uxCachedMeshWidth(session->cachedDocMesh, 48.0f);
        const bool cacheReady = session && snap.valid() && session->cachedRevision == snap.revision &&
                                !session->cachedAicmPath.empty() && !tab.meshCacheInvalidated &&
                                cachedGeometry;
        if (!cacheReady && now - s.background["cache_wait_started"].get<double>() < 3.0) return;
        const auto cachedTree = snap.valid() ? snap.tree() : nlohmann::json::object();
        nlohmann::json native;
        const bool readNative = st.worker.call("doc_tree", {{"doc_id", s.part}}, native, error, 15000);
        const auto nativeTree = native.is_object() ? native.value("tree", nlohmann::json()) : nlohmann::json();
        auto lengthIn = [&](const nlohmann::json& tree) {
            if (tree.is_object() && tree.contains("features") && tree["features"].is_array())
                for (const auto& feature : tree["features"])
                    if (feature.is_object() && feature.value("id", std::string()) == s.feature)
                        return uxNumber(feature.value("params", nlohmann::json::object())
                                            .value("length", nlohmann::json()));
            return std::numeric_limits<double>::quiet_NaN();
        };
        const auto* field = uxField("fillet", "radius", "##dim");
        const ImGuiID id = field ? field->value("id", ImGuiID(0)) : 0;
        const auto* input = id ? ImGui::GetInputTextState(id) : nullptr;
        const std::string buffer = input && input->TextA.Data ? input->TextA.Data : "";
        if (!uxCheck("parked_pm_callback_preserves_b_and_updates_a",
                     s.background["barrier"].is_object() && s.background["barrier"].value("ok", false) &&
                     session && snap.valid() && snap.docId == s.part &&
                     snap.revision == s.background["a_revision"].get<int>() + 1 &&
                     session->cachedRevision == snap.revision && cacheReady &&
                     std::abs(lengthIn(cachedTree) - 48.0) < 1e-6 &&
                     readNative && native.value("revision", -1) == snap.revision &&
                     std::abs(lengthIn(nativeTree) - 48.0) < 1e-6 &&
                     st.activeTab == s.baseline["b_tab"].get<int>() &&
                     st.docMirror.docId() == s.baseline["b_id"] &&
                     st.docMirror.revision() == s.background["b_revision"] &&
                     st.docMirror.tree() == s.background["b_tree"] &&
                     st.docMirror.featureStatus() == s.background["b_status"] &&
                     st.docTabs[st.activeTab].dirty == s.background["b_dirty"] &&
                     st.selectedFeatureId == s.background["b_selection"] &&
                     st.hasDocMesh && uxVisibleBounds(st) == s.background["b_bounds"] &&
                     st.bodyVisible == s.background["b_visibility"].get<std::vector<uint8_t>>() &&
                     st.meshGen() == s.background["b_mesh_gen"].get<uint64_t>() &&
                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pm())) ==
                         s.background["b_pm"].get<uint64_t>() &&
                     pm()->active() && pm()->activeFormType() == "fillet" &&
                     pm()->targetId() == s.background["b_target"].get<std::string>() &&
                     pm()->previewError().empty() &&
                     !pm()->acceptPending() && uxInlineError() &&
                     id && ImGui::GetCurrentContext()->ActiveId == id && buffer == "not-a-dimension",
                     {{"fixture", s.background}, {"cached_tree", cachedTree}, {"native", native},
                      {"native_error", error}, {"cached_geometry", cachedGeometry},
                      {"cache_ready", cacheReady}, {"cache_invalidated", tab.meshCacheInvalidated},
                      {"cache_revision", session ? session->cachedRevision : -1},
                      {"cached_path", session ? session->cachedAicmPath : ""},
                      {"cache_wait_seconds", now - s.background["cache_wait_started"].get<double>()},
                      {"b_tree", st.docMirror.tree()}, {"b_bounds", uxVisibleBounds(st)},
                      {"b_input", buffer}, {"items", ui::audit::observedItems()}})) return;
        shoot("parked_pm_b_after_callback"); uxNext(5224, 0); return;
    }
    case 5224:
        if (clickCancel()) uxNext(5225, 0);
        return;
    case 5225:
        if (!idle() || pm()->active()) return;
        if (!uxCheck("parked_pm_b_cancel_keeps_document",
                     st.docMirror.tree() == s.background["b_tree"] &&
                     st.docMirror.revision() == s.background["b_revision"] &&
                     st.docTabs[st.activeTab].dirty == s.background["b_dirty"],
                     {{"tree", st.docMirror.tree()}, {"fixture", s.background}})) return;
        uxRegressionDone("parked_mechanical", 5300); return;
    case 5300: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Piping footer part")) return;
        s.partTab = st.activeTab;
        s.part = st.docMirror.docId();
        nlohmann::json list, schematic, partTree;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, list, error, 15000);
        const bool readPart = st.worker.call("doc_tree", {{"doc_id", s.part}}, partTree, error, 15000);
        const bool created = st.worker.call("ecad_new", {{"kind", "sch"}}, schematic, error, 15000);
        if (!uxCheck("piping_footer_real_empty_documents",
                     listed && list.is_object() &&
                     list.value("studies", nlohmann::json()).is_array() && list["studies"].empty() &&
                     readPart && partTree.is_object() && partTree.value("tree", nlohmann::json()).is_object() &&
                     partTree.value("revision", -1) == st.docMirror.revision() &&
                     created && schematic.is_object() && !schematic.contains("code") &&
                     !schematic.value("doc_id", std::string()).empty() &&
                     schematic.value("tree", nlohmann::json()).is_object() &&
                     schematic.value("revision", -1) >= 0,
                     {{"studies", list}, {"part", partTree}, {"schematic", schematic}, {"error", error}})) return;
        s.baseline = {{"schematic", schematic["doc_id"]}, {"schematic_tree", schematic["tree"]},
                      {"schematic_revision", schematic["revision"]}, {"studies_before", list},
                      {"part_tree", partTree["tree"]}, {"part_revision", partTree["revision"]}};
        s.background = nlohmann::json::object();
        st.addEcadTab("sch", schematic.value("doc_id", std::string()),
                      schematic.value("revision", 0), "Piping footer schematic");
        s.baseline["ecad_tab"] = st.activeTab;
        // Let the new tab's genuine ECAD focus request finish before navigating away.
        uxNext(53001, 8); return;
    }
    case 53001:
        if (uxClick("##ws_2", "##MainMenuBar",
                    st.wantFocusEcad <= 0 && st.activeWorkspace == AppState::Workspace::Electronics))
            uxNext(53002, 8);
        return;
    case 53002:
        if (uxClick("Piping", "##RibbonBar")) uxNext(53003, 4);
        return;
    case 53003: {
        const auto availability = ui::commandAvailability("sim_piping_solve", ui::commandContext(st));
        const auto* item = uxRibbonItem("sim_piping_solve");
        if (!uxCheck("piping_footer_open_panel_action", st.simManager &&
                     st.activeWorkspace == AppState::Workspace::Simulate &&
                     st.activeTab == s.baseline["ecad_tab"] && st.ecadDocId == s.baseline["schematic"] &&
                     availability.visible && availability.enabled && item && item->value("visible", false) &&
                     item->value("enabled", true),
                     {{"reason", availability.reason ? availability.reason : ""},
                      {"item", item ? *item : nlohmann::json()}})) return;
        uxNext(53004, 0); return;
    }
    case 53004:
        if (uxClickItem("sim_piping_solve", "##RibbonBar",
                        [&]() { return uxRibbonItem("sim_piping_solve"); }))
            uxNext(53005, 8);
        return;
    case 53005:
        if (!uxCheck("piping_footer_panel_open_in_invalid_context",
                     st.simManager && st.simManager->piping().isOpen() &&
                     st.activeWorkspace == AppState::Workspace::Simulate &&
                     st.activeTab == s.baseline["ecad_tab"] &&
                     st.ecadDocId == s.baseline["schematic"],
                     {{"sidebar", st.simSidebarTab}})) return;
        uxNext(st.simSidebarTab == 1 ? 5301 : 53006, 0); return;
    case 53006:
        if (uxClickRail("##sim_tabstrip", "simM")) uxNext(5301, 4);
        return;
    case 5301:
        if (uxClickPipingNetworkTab()) uxNext(5302, 8);
        return;
    case 5302: {
        const auto availability = ui::commandAvailability("sim_piping_new", ui::commandContext(st));
        const nlohmann::json* button = nullptr;
        for (const auto& item : ui::audit::observedItems())
            if (shotLabel(item, "New network") && item.value("visible", false) &&
                !item.value("text_only", true) && !item.value("enabled", true)) {
                button = &item; break;
            }
        if (!uxCheck("piping_footer_invalid_context_disabled",
                     st.simManager && st.simManager->piping().isOpen() &&
                     !st.simManager->piping().network().is_object() &&
                     st.activeTab == s.baseline["ecad_tab"] && st.ecadDocId == s.baseline["schematic"] &&
                     availability.visible && !availability.enabled &&
                     availability.reason && availability.reason[0] && button,
                     {{"reason", availability.reason ? availability.reason : ""},
                      {"button", button ? *button : nlohmann::json()},
                      {"items", ui::audit::observedItems()}})) return;
        s.baseline["reason"] = availability.reason;
        s.baseline["disabled_button"] = *button;
        s.baseline["reason_hover_frames"] = 0;
        uxNext(5303, 0); return;
    }
    case 5303: {
        const ImVec2 point = shotPoint(s.baseline["disabled_button"]);
        ImGui::GetIO().AddMousePosEvent(point.x, point.y);
        const int frames = s.baseline.value("reason_hover_frames", 0);
        s.baseline["reason_hover_frames"] = frames + 1;
        if (frames < 4) return;
        const int textVertices = uxTooltipTextVertices();
        const bool reasonRendered = uxTooltipContains(s.baseline["reason"].get<std::string>());
        if (!uxCheck("piping_footer_disabled_reason_visible", reasonRendered && textVertices >= 4,
                     {{"reason", s.baseline["reason"]}, {"rendered_reason", reasonRendered},
                      {"tooltip_text_vertices", textVertices}, {"windows", ui::audit::observedWindows()}})) return;
        uxNext(5304, 0); return;
    }
    case 5304:
        if (uxTryActivate("disabled-piping-footer", "New network", nullptr,
                          [&]() { return &s.baseline["disabled_button"]; }, true, false, 0,
                          "click disabled footer")) uxNext(5305, 8);
        return;
    case 5305: {
        if (st.rpc.busy()) return;
        nlohmann::json list, partTree, schematic;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, list, error, 15000);
        const bool readPart = st.worker.call("doc_tree", {{"doc_id", s.part}}, partTree, error, 15000);
        const bool readSchematic = st.worker.call("ecad_tree", {{"doc_id", s.baseline["schematic"]}},
                                                  schematic, error, 15000);
        if (!uxCheck("piping_footer_disabled_click_no_mutation",
                     listed && list == s.baseline["studies_before"] &&
                     readPart && partTree.is_object() &&
                     partTree.value("tree", nlohmann::json()) == s.baseline["part_tree"] &&
                     partTree.value("revision", -1) == s.baseline["part_revision"] &&
                     readSchematic && schematic.is_object() &&
                     schematic.value("tree", nlohmann::json()) == s.baseline["schematic_tree"] &&
                     schematic.value("revision", -1) == s.baseline["schematic_revision"] &&
                     st.activeTab == s.baseline["ecad_tab"] &&
                     st.ecadDocId == s.baseline["schematic"] &&
                     st.simManager && !st.simManager->piping().network().is_object(),
                     {{"studies", list}, {"part", partTree}, {"schematic", schematic}, {"error", error}})) return;
        st.switchToTab(s.partTab);
        uxNext(53051, 8); return;
    }
    case 53051:
        if (uxClickItem("sim_piping_solve", "##RibbonBar",
                        [&]() { return uxRibbonItem("sim_piping_solve"); },
                        !st.rpc.busy() && st.activeTab == s.partTab && st.docMirror.docId() == s.part))
            uxNext(5306, 8);
        return;
    case 5306:
        if (uxClickPipingNetworkTab()) uxNext(5307, 8);
        return;
    case 5307: {
        if (st.rpc.busy()) return;
        const auto availability = ui::commandAvailability("sim_piping_new", ui::commandContext(st));
        if (!availability.enabled) return; // normal manager tick refreshes the active part's list
        if (!uxCheck("piping_footer_valid_empty_context",
                     st.activeTab == s.partTab && st.docMirror.docId() == s.part &&
                     st.simManager && !st.simManager->piping().network().is_object() &&
                     shotItem("New network") != nullptr,
                     {{"items", ui::audit::observedItems()}})) return;
        uxNext(5308, 0); return;
    }
    case 5308:
        if (uxClick("New network")) uxNext(5309, 8);
        return;
    case 5309: {
        if (st.rpc.busy()) return;
        nlohmann::json list, schematic;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, list, error, 15000);
        const bool readSchematic = st.worker.call("ecad_tree", {{"doc_id", s.baseline["schematic"]}},
                                                  schematic, error, 15000);
        nlohmann::json found;
        if (list.is_object())
            for (const auto& item : list.value("studies", nlohmann::json::array()))
                if (item.is_object() && item.value("type", std::string()) == "piping_network") found = item;
        const auto params = found.is_object() ? found.value("params", nlohmann::json::object())
                                              : nlohmann::json::object();
        const auto network = params.is_object() ? params.value("piping", nlohmann::json())
                                                : nlohmann::json();
        if (!uxCheck("piping_footer_created_in_origin_without_stealing_view",
                     listed && list.is_object() &&
                     list.value("studies", nlohmann::json()).is_array() && list["studies"].size() == 1 &&
                     found.is_object() && !found.value("id", std::string()).empty() &&
                     network.is_object() && network.value("schema", std::string()) == "aicad.piping/1" &&
                     !network.value("id", std::string()).empty() &&
                     network.value("runs", nlohmann::json()).is_array() && network["runs"].empty() &&
                     network.value("fittings", nlohmann::json()).is_array() && network["fittings"].empty() &&
                     readSchematic && schematic.is_object() &&
                     schematic.value("tree", nlohmann::json()) == s.baseline["schematic_tree"] &&
                     schematic.value("revision", -1) == s.baseline["schematic_revision"] &&
                     s.background.value("switched", false) &&
                     s.background.value("interaction_busy_after_click", false) && !st.rpc.interactionBusy() &&
                     st.activeTab == s.baseline["ecad_tab"] && st.ecadDocId == s.baseline["schematic"],
                     {{"studies", list}, {"schematic", schematic}, {"error", error},
                      {"fixture", s.baseline}, {"background", s.background}})) return;
        s.baseline["network_id"] = found["id"];
        s.baseline["network"] = network;
        st.switchToTab(s.partTab);
        uxNext(5310, 8); return;
    }
    case 5310: {
        if (st.rpc.busy() || st.activeTab != s.partTab || st.docMirror.docId() != s.part) return;
        const std::string path = (std::filesystem::absolute(s.dir) / "piping_footer.step+").string();
        nlohmann::json opened, list;
        const bool saved = st.docMirror.save(st.worker, path, error);
        const bool reopened = saved && st.worker.call("doc_open", {{"path", path}}, opened, error, 15000);
        const std::string doc = opened.is_object() ? opened.value("doc_id", std::string()) : "";
        const bool listed = !doc.empty() && st.worker.call("sim_study_list", {{"doc_id", doc}}, list, error, 15000);
        nlohmann::json found;
        if (list.is_object())
            for (const auto& item : list.value("studies", nlohmann::json::array()))
                if (item.is_object() && item.value("id", std::string()) == s.baseline["network_id"])
                    found = item;
        if (!uxCheck("piping_footer_saved_network_roundtrip",
                     listed && doc != s.part && found.is_object() &&
                     found.value("type", std::string()) == "piping_network" &&
                     found.value("params", nlohmann::json::object()).is_object() &&
                     found["params"].value("piping", nlohmann::json()) == s.baseline["network"] &&
                     st.activeTab == s.partTab && st.docMirror.docId() == s.part,
                     {{"opened", opened}, {"studies", list}, {"error", error}})) return;
        uxRegressionDone("piping_footer", 5400); return;
    }
    case 5400: {
        // Reopen a cut written through the kernel's two-body shorthand. Changing
        // the operation in the rendered form must keep both operands intact.
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("boolean_editor_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        const auto cut = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Plate"},
                {"params", {{"length", 40.0}, {"width", 20.0}, {"height", 10.0}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Cutter"},
                {"params", {{"length", 12.0}, {"width", 8.0}, {"height", 20.0}, {"merge", false}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "boolean"}, {"name", "Opening"},
                {"params", {{"op", "cut"}, {"a", "f1"}, {"b", "f2"}}}}}}
        }));
        s.feature = cut.id_map.is_object() ? cut.id_map.value("$2", std::string()) : "";
        const auto mass = uxMass(st);
        if (!uxCheck("boolean_editor_open_cut", cut.ok && !s.feature.empty() &&
                     st.loadDocMesh(cut.aicm_path, error) && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) - 7040.0) < 0.01 &&
                     pm()->openForEdit(st, s.feature),
                     {{"mass", mass}, {"status", cut.feature_status}, {"error", cut.error_message},
                      {"mesh_error", error}})) return;
        uxNext(5401, 6); return;
    }
    case 5401:
        shoot("boolean_editor_cut"); uxNext(5402); return;
    case 5402:
        if (uxFieldClick("boolean", "op", "##combo")) uxNext(5403);
        return;
    case 5403:
        if (uxClick("Intersect", "##Combo")) uxNext(5404, 0);
        return;
    case 5404:
        if (clickOk()) uxNext(5405, 4);
        return;
    case 5405: {
        // A background catalog refresh can outlive the entire edit.
        if (st.rpc.documentLaneBusy() || st.rebuildsInFlight ||
            pm()->previewPending() || pm()->acceptPending()) return;
        const auto feature = current();
        const auto mass = uxMass(st);
        if (!uxCheck("boolean_editor_intersection", !pm()->active() && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) - 960.0) < 0.01 &&
                     feature.contains("params") && feature["params"].value("op", "") == "intersect" &&
                     !feature["params"].contains("a") && !feature["params"].contains("b"),
                     {{"mass", mass}, {"feature", feature}, {"error", pm()->previewError()}})) return;
        uxRegressionDone("boolean_editor", 0); return;
    }
    default:
        if (s.step >= 6000) { manufacture(); return; }
        uxCheck("unexpected_step", false, {{"step", s.step}});
        return;
    }
}

}  // namespace scenario_detail
