#include "scenarios_ux_internal.h"
#include "../core/app_state.h"
#include "../app_commands.h"
#include "../renderer.h"
#include "camera_anim.h"
#include "sim_manager.h"
#include "sketch_mode.h"
#include "sketch3d_mode.h"
#include "ui_audit.h"
#include "viewport_panel.h"
#include "layout.h"
#include "firmware/fw_workspace.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>

namespace scenario_detail {

void UxQualityFrame::sketchAndStudies() {
    auto& st = app;
    auto& s = shot;
    std::string error;
    switch (s.step) {
    case 3800: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        const std::string basePath = (std::filesystem::absolute(s.dir) / "motion_base.step+").string();
        const std::string armPath = (std::filesystem::absolute(s.dir) / "motion_arm.step+").string();
        auto savePart = [&](const char* name, const std::string& path, double length,
                            double width, double height) {
            if (!uxNewBox(st, name)) return false;
            const auto edited = st.docMirror.applyOps(st.worker, nlohmann::json::array({
                {{"op", "edit_feature"}, {"id", s.box},
                 {"params", {{"length", length}, {"width", width}, {"height", height}}}}
            }));
            const bool saved = edited.ok && st.docMirror.save(st.worker, path, error);
            return uxCheck("presented_motion_part_saved", saved,
                           {{"path", path}, {"status", edited.feature_status},
                            {"error", edited.error_message}, {"save_error", error}});
        };
        if (!savePart("Motion ground", basePath, 60.0, 40.0, 10.0) ||
            !savePart("Motion arm", armPath, 10.0, 10.0, 50.0)) return;
        if (!uxCheck("presented_motion_new_assembly", st.docMirror.newAssembly(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(true);
        const auto inserted = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "asm_insert_component"}, {"source", {{"path", basePath}}},
             {"name", "Ground"}, {"fixed", true}},
            {{"op", "asm_insert_component"}, {"source", {{"path", armPath}}},
             {"name", "Arm"}, {"fixed", false},
             {"transform", {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 60, 0, 0, 0, 1}}}
        }));
        const std::string ground = inserted.id_map.is_object()
            ? inserted.id_map.value("$0", std::string()) : "";
        const std::string arm = inserted.id_map.is_object()
            ? inserted.id_map.value("$1", std::string()) : "";
        if (!uxCheck("presented_motion_components", inserted.ok && !ground.empty() && !arm.empty(),
                     {{"tree", inserted.tree}, {"status", inserted.feature_status},
                      {"error", inserted.error_message}})) return;
        const auto mate = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "asm_add_mate"}, {"mate", {{"type", "distance"}, {"value", {{"value", 60.0}, {"expr", nullptr}}},
                {"align", "aligned"}, {"suppressed", false},
                {"refs", nlohmann::json::array({
                    {{"component", ground}, {"selector", {{"kind", "face"}, {"centroid", {0, 0, 5}}}}},
                    {{"component", arm}, {"selector", {{"kind", "face"}, {"centroid", {0, 0, 25}}}}}
                })}}}}
        }));
        const bool mesh = mate.ok && !mate.aicm_path.empty() && st.loadDocMesh(mate.aicm_path, error);
        if (!uxCheck("presented_motion_drivable_mate", mesh && mate.id_map.is_object() &&
                     !mate.id_map.value("$0", std::string()).empty(),
                     {{"tree", mate.tree}, {"status", mate.feature_status},
                      {"error", mate.error_message}, {"mesh_error", error}})) return;
        st.ribbonTab = AppState::RT_Assembly;
        const auto snapshot = st.docMirror.snapshot();
        auto& tab = st.docTabs[st.activeTab];
        tab.kind = AppState::DocTab::TabKind::Part;
        tab.aiHandoff = true;
        tab.handoffDocId = tab.docId;
        const bool restored = st.docMirror.restoreSnapshot(snapshot);
        tab.isAssembly = false;
        if (!uxCheck("presented_motion_hydrated_snapshot",
                     restored && snapshot.valid() && tab.docId == snapshot.docId &&
                     tab.docId == st.docMirror.docId() &&
                     st.docMirror.tree().value("schema", std::string()) == "aicad.asm/1",
                     {{"tab_doc_id", tab.docId}, {"snapshot_doc_id", snapshot.docId},
                      {"tree", st.docMirror.tree()}})) return;
        uxNext(3801, 8); return;
    }
    case 3801: {
        if (st.rpc.busy()) return;
        const auto& tab = st.docTabs[st.activeTab];
        if (!uxCheck("presented_motion_legacy_identity", st.simManager && st.ribbonDispatch &&
                     tab.kind == AppState::DocTab::TabKind::Part &&
                     tab.docId == st.docMirror.docId() &&
                     st.docMirror.tree().value("schema", std::string()) == "aicad.asm/1",
                     {{"tab_kind", static_cast<int>(tab.kind)}, {"tab_doc_id", tab.docId},
                      {"mirror_doc_id", st.docMirror.docId()}})) return;
        if (!uxContext(st, "presented_motion_consumer", {{"sim_motion_study", true}})) return;
        st.ribbonDispatch("sim_motion_study");
        uxNext(3802, 8); return;
    }
    case 3802: {
        if (st.rpc.busy()) return;
        nlohmann::json actual;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", st.docMirror.docId()}},
                                           actual, error, 15000);
        const auto definition = st.simManager ? st.simManager->activeStudyDefinition() : nlohmann::json();
        const std::string selected = st.simManager ? st.simManager->activeStudyId() : "";
        bool found = false;
        if (actual.is_object() && actual.contains("studies") && actual["studies"].is_array())
            for (const auto& study : actual["studies"])
                found = found || (study.is_object() && study.value("id", "") == selected &&
                                  study.value("type", "") == "motion");
        if (!uxCheck("presented_motion_opens_real_study",
                     listed && !selected.empty() && found && definition.is_object() &&
                     definition.value("id", "") == selected && definition.value("type", "") == "motion",
                     {{"selected", selected}, {"definition", definition}, {"native", actual},
                      {"error", error}, {"tab_kind", static_cast<int>(st.docTabs[st.activeTab].kind)}}))
            return;
        st.simManager->configureActiveMotion(st, 60.0f, 100.0f, 8);
        uxNext(3803, 0); return;
    }
    case 3803:
        if (st.rpc.busy()) return;
        if (!uxCheck("presented_motion_run_dispatch", st.simManager && st.ribbonDispatch &&
                     st.docTabs[st.activeTab].kind == AppState::DocTab::TabKind::Part,
                     {{"status", st.status}, {"tree", st.docMirror.tree()}})) return;
        st.ribbonDispatch("sim_run");
        uxNext(3804, 8); return;
    case 3804:
        if (st.rpc.busy() || (st.simManager && st.simManager->runUi().running)) return;
        if (!uxCheck("presented_motion_real_trajectory",
                     st.simManager && st.simManager->motionHasResult() &&
                     st.simManager->motionFrameCount() > 1 &&
                     st.docTabs[st.activeTab].kind == AppState::DocTab::TabKind::Part,
                     {{"status", st.status}, {"frames", st.simManager ? st.simManager->motionFrameCount() : 0},
                      {"study", st.simManager ? st.simManager->activeStudyDefinition() : nlohmann::json()}}))
            return;
        uxRegressionDone("presented_motion", 3900); return;
    case 3900: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        st.suppressToasts = false;
        if (!uxCheck("sketch2d_cancel_new_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        const auto built = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", nlohmann::json::array({
                    {{"id", "e1"}, {"type", "circle"}, {"center", {0, 0}}, {"radius", 4.0},
                     {"construction", false}},
                    {{"id", "e2"}, {"type", "point"}, {"p", {8, 8}}, {"construction", false}}
                })}, {"constraints", nlohmann::json::array()}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Downstream solid"},
                {"params", {{"mode", "boss"}, {"end", "blind"}, {"depth", 5.0}}},
                {"refs", {{"profile", nlohmann::json::array({{{"kind", "region"}, {"sketch", "$0"}}})}}}}}}
        }));
        s.secondary = built.id_map.is_object() ? built.id_map.value("$0", std::string()) : "";
        s.feature = built.id_map.is_object() ? built.id_map.value("$1", std::string()) : "";
        const bool loaded = built.ok && !built.aicm_path.empty() && st.loadDocMesh(built.aicm_path, error);
        s.baseline = {{"tree", st.docMirror.tree()}, {"mass", uxMass(st)}};
        if (!uxCheck("sketch2d_cancel_fixture", loaded && !s.secondary.empty() && !s.feature.empty() &&
                     uxSolid(s.baseline["mass"]) && st.sketchMode->enterForFeature(st, s.secondary),
                     {{"tree", built.tree}, {"status", built.feature_status},
                      {"error", built.error_message}, {"mesh_error", error}})) return;
        uxNext(3901, 4); return;
    }
    case 3901: {
        st.sketchMode->selectEntities({"e2"});
        const bool handled = st.sketchMode->onRibbonCommand(st, "sk_construction");
        s.baseline["accepted_tree"] = st.docMirror.tree();
        s.baseline["accepted_revision"] = st.docMirror.revision();
        const auto* sketch = uxFeature(st, s.secondary);
        bool constructionPoint = false;
        if (sketch && sketch->contains("params") && (*sketch)["params"].contains("entities"))
            for (const auto& entity : (*sketch)["params"]["entities"])
                if (entity.is_object() && entity.value("id", "") == "e2")
                    constructionPoint = entity.value("construction", false);
        if (!uxCheck("sketch2d_accepted_edit", handled && constructionPoint,
                     {{"tree", st.docMirror.tree()}, {"revision", st.docMirror.revision()}})) return;
        // A whole circle may become construction while its extrusion is rolled back.
        // A sub-element cannot be toggled on its own and must fail validation.
        const auto refused = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "sketch_toggle_construction"}, {"sketch", s.secondary}, {"id", "e1.center"}}
        }));
        if (!uxCheck("sketch2d_native_atomic_refusal", !refused.ok && refused.rejected &&
                     refused.unchanged && st.docMirror.revision() == s.baseline["accepted_revision"] &&
                     st.docMirror.tree() == s.baseline["accepted_tree"],
                     {{"error", refused.error_message}, {"status", refused.feature_status},
                      {"revision", st.docMirror.revision()}})) return;
        uxNext(3902, 0); return;
    }
    case 3902: {
        st.sketchMode->selectEntities({"e1.center"});
        const bool handled = st.sketchMode->onRibbonCommand(st, "sk_construction");
        nlohmann::json toasts = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.msg.find("Construction:") != std::string::npos)
                    toasts.push_back(toast.msg);
        }
        if (!uxCheck("sketch2d_editor_refusal_keeps_live_state",
                     handled && st.sketchMode->active() && !toasts.empty() &&
                     st.docMirror.revision() == s.baseline["accepted_revision"] &&
                     st.docMirror.tree() == s.baseline["accepted_tree"],
                     {{"toasts", toasts}, {"tree", st.docMirror.tree()},
                      {"revision", st.docMirror.revision()}})) return;
        shoot("sketch2d_refusal"); uxNext(3903); return;
    }
    case 3903:
        // Reopening the active sketch from the tree must preserve the original Cancel target.
        if (!uxCheck("sketch2d_cancel_refresh", st.sketchMode->enterForFeature(st, s.secondary), {}))
            return;
        if (!uxCheck("sketch2d_cancel_command", st.sketchMode->onRibbonCommand(st, "sketch_cancel"), {}))
            return;
        uxNext(3904, 4); return;
    case 3904: {
        if (st.sketchMode->active()) return;   // the revert is on the async lane
        const auto& tree = st.docMirror.tree();
        const auto mass = uxMass(st);
        if (!uxCheck("sketch2d_cancel_restores_checkpoint",
                     !st.sketchMode->active() && tree.is_object() && tree.contains("features") &&
                     s.baseline["tree"].contains("features") &&
                     tree["features"] == s.baseline["tree"]["features"] && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) -
                              s.baseline["mass"].value("volume_mm3", 0.0)) < 1e-6,
                     {{"before", s.baseline["tree"]}, {"after", tree},
                      {"before_mass", s.baseline["mass"]}, {"after_mass", mass}})) return;
        uxNext(3905, 4); return;
    }
    case 3905: {
        if (ui::cameraAnimating()) return;
        if (!uxCheck("sketch2d_external_enter", st.sketchMode->enterForFeature(st, s.secondary), {}))
            return;
        // This edit bypasses the sketch session. A refresh must not give Cancel
        // permission to undo another editor's change.
        const auto external = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "sketch_toggle_construction"}, {"sketch", s.secondary}, {"id", "e2"}}
        }));
        if (!uxCheck("sketch2d_external_refresh", external.ok &&
                     st.sketchMode->enterForFeature(st, s.secondary),
                     {{"error", external.error_message}})) return;
        if (!uxCheck("sketch2d_cancel_command_external",
                     st.sketchMode->onRibbonCommand(st, "sketch_cancel"), {})) return;
        uxNext(3906, 0); return;
    }
    case 3906: {
        if (st.sketchMode->active()) return;   // the finish is on the async lane
        const auto& after = st.docMirror.tree();
        if (!uxCheck("sketch2d_cancel_preserves_external_edit",
                     after.contains("features") &&
                     after["features"] == s.baseline["accepted_tree"]["features"],
                     {{"after", after}})) return;
        uxRegressionDone("sketch2d_cancel", 3950); return;
    }
    case 3950: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("sketch_framing_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        // Both construction curves lie inside the profile. Their unswept circle
        // or a square enclosing the ellipse would shift the pivot off the part.
        const auto built = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Offset circle"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", {{{"id", "e1"}, {"type", "circle"},
                    {"center", {80.0, 50.0}}, {"radius", 12.0}},
                    {{"id", "e2"}, {"type", "arc"}, {"construction", true},
                     {"center", {40.0, 50.0}}, {"radius", 40.0}, {"start", 350.0}, {"end", 10.0}, {"ccw", true}},
                    {{"id", "e3"}, {"type", "ellipse"}, {"construction", true},
                     {"center", {87.0, 50.0}}, {"rx", 8.0}, {"ry", 2.0}, {"rot", 90.0}}}},
                    {"constraints", nlohmann::json::array()}}}}}}
        }));
        s.feature = built.id_map.is_object() ? built.id_map.value("$0", std::string()) : "";
        ui::cancelCameraAnimation();
        st.yaw = 35; st.pitch = 28; st.zoom = 1.0f;
        st.pan[0] = st.pan[1] = st.pan[2] = 0;
        if (!uxCheck("sketch_framing_enter", built.ok && !s.feature.empty() &&
                     (built.aicm_path.empty() || st.loadDocMesh(built.aicm_path, error)) &&
                     st.sketchMode->enterForFeature(st, s.feature),
                     {{"status", built.feature_status}, {"error", built.error_message},
                      {"mesh_error", error}})) return;
        uxNext(3951, 6); return;
    }
    case 3951: {
        Vec3 pivot;
        const bool centered = st.sketchMode->sketchOrbitCenter(pivot);
        if (!uxCheck("sketch_framing_top", centered && std::abs(pivot.x - 80) < 0.01f &&
                     std::abs(pivot.y - 50) < 0.01f && std::abs(st.yaw) < 0.01f && st.pitch > 88,
                     {{"center", {pivot.x, pivot.y}}, {"yaw", st.yaw}, {"pitch", st.pitch}})) return;
        shoot("sketch_framing_circle");
        uxNext(3952); return;
    }
    case 3952: {
        // Refresh the same sketch, finish and extrude before another viewport frame.
        st.pan[0] = 0.12f;
        const bool refreshed = st.sketchMode->enterForFeature(st, s.feature);
        if (!uxCheck("sketch_framing_refresh", refreshed && std::abs(st.pan[0] - 0.12f) < 1e-5f,
                     {{"pan", st.pan[0]}})) return;
        st.sketchMode->exitSketch(st, true);
        const auto profile = nlohmann::json::array({{{"kind", "region"}, {"sketch", s.feature}}});
        const auto solid = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
                {"params", {{"depth", 10.0}, {"mode", "boss"}, {"end", "blind"}}},
                {"refs", {{"profile", profile}}}}}}
        }));
        if (!uxCheck("sketch_framing_extrude", solid.ok && !solid.aicm_path.empty() &&
                     st.loadDocMesh(solid.aicm_path, error),
                     {{"status", solid.feature_status}, {"error", solid.error_message},
                      {"mesh_error", error}})) return;
        uxNext(3953, 6); return;
    }
    case 3953: {
        if (ui::cameraAnimating() || st.rpc.documentLaneBusy() || st.rebuildsInFlight) return;
        const Vec3 center = st.renderer->modelCenter();
        if (!uxCheck("sketch_framing_return", st.hasDocMesh && st.renderer->bodyCount() == 1 &&
                     std::abs(center.x - 80) < 0.05f && std::abs(center.y - 50) < 0.05f &&
                     std::abs(center.z - 5) < 0.05f && std::abs(st.yaw - 35) < 0.01f &&
                     std::abs(st.pitch - 28) < 0.01f && std::abs(st.pan[0]) < 1e-5f && uxSolid(uxMass(st)),
                     {{"center", {center.x, center.y, center.z}},
                      {"yaw", st.yaw}, {"pitch", st.pitch}, {"pan", st.pan[0]}})) return;
        st.pan[0] = 0.4f;
        st.zoom = 2.0f;
        uxNext(3958, 5); return;
    }
    case 3958: {
        auto fit = [&]() -> const nlohmann::json* {
            auto* window = ImGui::FindWindowByName("Viewport###Viewport");
            if (!window) return nullptr;
            const int index = 0;
            ImGuiID id = ImHashStr("##headsup", 0, window->ID);
            id = ImHashData(&index, sizeof(index), id);
            id = ImHashStr("##hb", 0, id);
            return ui::audit::observedItemById(id, window->Name, s.fieldObservation)
                       ? &s.fieldObservation : nullptr;
        };
        if (uxClickOwned("viewport_fit_button_owns_click", "##hb", "Viewport", fit))
            uxNext(3959, 4);
        return;
    }
    case 3959: {
        if (ui::cameraAnimating()) return;
        if (!uxCheck("viewport_fit_reframes_zoomed_part",
                     std::fabs(st.zoom - 1.0f) < 1e-5f && std::fabs(st.pan[0]) < 1e-5f,
                     {{"zoom", st.zoom}, {"pan", st.pan[0]}})) return;
        const nlohmann::json face = {{"kind", "face"}, {"surf", "plane"},
            {"centroid", {80.0, 50.0, 10.0}}, {"axis", {0.0, 0.0, 1.0}}, {"owner_feature", nullptr}};
        s.feature = st.sketchMode->createSketchOnPlane(st, face);
        if (!uxCheck("sketch_framing_new_face", !s.feature.empty(), {})) return;
        st.pan[0] = 0.75f;
        st.zoom = 1.15f;
        uxNext(3954, 6); return;
    }
    case 3954: {
        if (st.rpc.documentLaneBusy() || st.rebuildsInFlight) return;
        Vec3 pivot;
        if (!uxCheck("sketch_framing_empty_face", st.sketchMode->sketchOrbitCenter(pivot) &&
                     length(pivot - st.renderer->modelCenter()) < 0.05f, {})) return;
        s.baseline = {{"pivot", {pivot.x, pivot.y, pivot.z}}, {"yaw", st.yaw}, {"pitch", st.pitch}};
        shoot("sketch_framing_before_circle");
        uxNext(3955); return;
    }
    case 3955: {
        const auto added = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "sketch_add_entity"}, {"sketch", s.feature},
             {"entity", {{"type", "circle"}, {"center", {-7.0, 0.0}}, {"radius", 2.0}}}}
        }));
        if (!uxCheck("sketch_framing_add_circle", added.ok && st.sketchMode->enterForFeature(st, s.feature),
                     {{"error", added.error_message}})) return;
        uxNext(3956, 6); return;
    }
    case 3956: {
        Vec3 pivot;
        const auto& p = s.baseline["pivot"];
        if (!uxCheck("sketch_framing_camera_stable", st.sketchMode->sketchOrbitCenter(pivot) &&
                     length(pivot - Vec3{p[0].get<float>(), p[1].get<float>(), p[2].get<float>()}) < 1e-5f &&
                     st.pan[0] == 0.75f && st.zoom == 1.15f &&
                     st.yaw == s.baseline["yaw"].get<float>() && st.pitch == s.baseline["pitch"].get<float>(),
                     {{"pivot", {pivot.x, pivot.y, pivot.z}}, {"pan", st.pan[0]}, {"zoom", st.zoom}})) return;
        shoot("sketch_framing_after_circle");
        uxNext(3957); return;
    }
    case 3957: {
        ui::applyViewPreset(st, ui::ViewPreset::ZoomFit);
        Vec3 pivot;
        if (!uxCheck("sketch_framing_fit_body", st.sketchMode->sketchOrbitCenter(pivot) &&
                     st.pan[0] == 0 && st.zoom > 0 &&
                     length(pivot - st.renderer->modelCenter()) + st.renderer->modelRadius()
                         <= st.renderer->effectiveSceneRadius() / st.zoom + 1e-4f, {})) return;
        st.sketchMode->exitSketch(st, true);
        uxRegressionDone("sketch_framing", 4000); return;
    }
    case 4000: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        st.suppressToasts = false;
        if (!uxCheck("equation_rejection_new_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        const auto built = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "UXBoxLength"}, {"expr", "10"}},
            {{"op", "add_feature"}, {"feature", {{"type", "box"}, {"name", "Equation box"},
                {"params", {{"length", {{"value", 10.0}, {"expr", "UXBoxLength"}}},
                            {"width", 20.0}, {"height", 20.0}, {"centered", true}}}}}}
        }));
        s.feature = built.id_map.is_object() ? built.id_map.value("$1", std::string()) : "";
        const bool loaded = built.ok && !built.aicm_path.empty() && st.loadDocMesh(built.aicm_path, error);
        s.baseline = {{"tree", st.docMirror.tree()}, {"revision", st.docMirror.revision()},
                      {"mass", uxMass(st)}};
        if (!uxCheck("equation_rejection_fixture", loaded && !s.feature.empty() &&
                     uxSolid(s.baseline["mass"]),
                     {{"tree", built.tree}, {"status", built.feature_status},
                      {"error", built.error_message}, {"mesh_error", error}})) return;
        const auto rejected = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "UXBoxLength"}, {"expr", "0"}}
        }));
        if (!uxCheck("equation_native_atomic_refusal", !rejected.ok && rejected.rejected &&
                     rejected.unchanged && !rejected.error_message.empty() &&
                     st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.revision() == s.baseline["revision"],
                     {{"error", rejected.error_message}, {"status", rejected.feature_status},
                      {"revision", st.docMirror.revision()}})) return;
        s.baseline["rejection"] = rejected.error_message;
        st.showEquations = true;
        uxNext(4001); return;
    }
    case 4001:
        if (uxClick("##expr", "Equations")) uxNext(4002, 0);
        return;
    case 4002:
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        ImGui::GetIO().AddKeyEvent(ImGuiKey_A, true);
        uxNext(4003, 0); return;
    case 4003:
        ImGui::GetIO().AddKeyEvent(ImGuiKey_A, false);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        uxNext(4004, 0); return;
    case 4004:
        ImGui::GetIO().AddInputCharactersUTF8("0");
        uxNext(4005, 0); return;
    case 4005: {
        const auto* item = shotItem("##expr", true, "Equations");
        const ImGuiID id = item ? item->value("id", ImGuiID(0)) : 0;
        const auto* input = id ? ImGui::GetInputTextState(id) : nullptr;
        const std::string text = input && input->TextA.Data ? input->TextA.Data : "";
        if (!uxCheck("equation_rejection_live_input",
                     id && id == ImGui::GetCurrentContext()->ActiveId && text == "0",
                     {{"text", text}, {"item", item ? *item : nlohmann::json()}})) return;
        uxNext(4006, 0); return;
    }
    case 4006:
        if (s.input.key(ImGuiKey_Enter)) uxNext(4007, 3);
        return;
    case 4007: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        nlohmann::json feedback = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.msg.find("Edit equation:") != std::string::npos)
                    feedback.push_back(toast.msg);
        }
        const auto mass = uxMass(st);
        bool hasNativeReason = false;
        const std::string reason = s.baseline.value("rejection", std::string());
        for (const auto& message : feedback)
            hasNativeReason = hasNativeReason || message.get<std::string>().find(reason) != std::string::npos;
        if (!uxCheck("equation_rejection_visible_without_mutation",
                     !reason.empty() && hasNativeReason && st.docMirror.tree() == s.baseline["tree"] &&
                     st.docMirror.revision() == s.baseline["revision"] && uxSolid(mass),
                     {{"feedback", feedback}, {"native_reason", reason}, {"tree", st.docMirror.tree()},
                      {"revision", st.docMirror.revision()}, {"mass", mass}})) return;
        shoot("equation_rejection_feedback"); uxNext(4008); return;
    }
    case 4008:
        st.showEquations = false;
        uxRegressionDone("equation_rejection", 4050); return;
    case 4050: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("curve_new_part", st.docMirror.newPart(st.worker, error), {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        st.yaw = 35; st.pitch = 24;
        s.feature = st.sketchMode->createSketchOnPlane(st, "plane.top");
        if (!uxCheck("curve_sketch", !s.feature.empty() && st.sketchMode->active(), {})) return;
        uxNext(4051, 4); return;
    }
    case 4051:
        if (!uxCheck("curve_tool", st.sketchMode->onRibbonCommand(st, "sk_spline_equation"), {})) return;
        uxNext(4052, 4); return;
    case 4052:
        shoot("equation_curve_dialog");
        uxNext(4058); return;
    case 4058:
        if (uxClick("Circle", "##SketchEqCurve")) uxNext(4053, 3);
        return;
    case 4053:
        if (uxClick("OK", "##SketchEqCurve")) uxNext(4054, 6);
        return;
    case 4054: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        nlohmann::json result;
        const bool queried = st.worker.call("doc_sketch_regions",
            {{"doc_id", st.docMirror.docId()}, {"sketch", s.feature}}, result, error);
        if (!uxCheck("curve_closed", queried && result.contains("regions") &&
                     result["regions"].size() == 1 &&
                     std::abs(result["regions"][0].value("area", 0.0) - 25.0 * std::acos(-1.0)) < 0.001,
                     {{"error", error}, {"status", st.sketchMode->statusLine()},
                      {"tree", st.docMirror.tree()}})) return;
        shoot("equation_curve_sketch");
        uxNext(4055); return;
    }
    case 4055:
        st.sketchMode->exitSketch(st, true);
        uxNext(4056, 4); return;
    case 4056: {
        if (ui::cameraAnimating() || st.rpc.busy() || st.rebuildsInFlight) return;
        const auto profile = nlohmann::json::array({{{"kind", "region"}, {"sketch", s.feature}}});
        const auto solid = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "extrude"}, {"name", "Boss"},
                {"params", {{"depth", 5.0}, {"mode", "boss"}, {"end", "blind"}}},
                {"refs", {{"profile", profile}}}}}}
        }));
        if (!uxCheck("curve_extrude", solid.ok && !solid.aicm_path.empty() &&
                     st.loadDocMesh(solid.aicm_path, error),
                     {{"error", solid.error_message}, {"mesh_error", error}})) return;
        uxNext(4057, 8); return;
    }
    case 4057: {
        const auto mass = uxMass(st);
        if (!uxCheck("curve_volume", uxSolid(mass) && mass.value("body_count", 0) == 1 &&
                     std::abs(mass.value("volume_mm3", 0.0) - 125.0 * std::acos(-1.0)) < 0.005,
                     {{"mass", mass}})) return;
        uxRegressionDone("equation_curve", 4100); return;
    }
    case 4100:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Study identity fixture")) return;
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation;
        s.part = st.docMirror.docId();
        uxNext(4101, 8); return;
    case 4101: {
        if (st.rpc.busy() || !st.simManager) return;
        nlohmann::json replies = nlohmann::json::array();
        for (const auto& entry : std::array<std::pair<const char*, const char*>, 3>{{
                 {"static", "Identity A"}, {"modal", "Identity B"}, {"static", "Identity C"}}}) {
            nlohmann::json result;
            const bool added = st.worker.call("sim_study_add",
                {{"doc_id", s.part}, {"study", {{"type", entry.first}, {"name", entry.second}}}},
                result, error, 15000);
            if (!uxCheck("study_identity_native_add", added && result.is_object() &&
                         !result.contains("code") && !result.value("study_id", std::string()).empty(),
                         {{"response", result}, {"error", error}})) return;
            replies.push_back(result);
        }
        s.baseline = {{"a", replies[0]["study_id"]}, {"b", replies[1]["study_id"]},
                      {"c", replies[2]["study_id"]}, {"adds", replies}};
        st.simManager->markStudiesStale();
        st.simManager->refresh(st);
        uxNext(4102, 0); return;
    }
    case 4102: {
        if (st.rpc.busy()) return;
        auto* sm = st.simManager;
        const std::string a = s.baseline.value("a", std::string());
        const std::string b = s.baseline.value("b", std::string());
        const std::string c = s.baseline.value("c", std::string());
        if (!uxCheck("study_identity_initial_list", sm && sm->studyCount() == 3 &&
                     sm->selectStudyById(st, c) && sm->activeStudyId() == c,
                     {{"count", sm ? sm->studyCount() : -1}, {"a", a}, {"b", b}, {"c", c}}))
            return;
        nlohmann::json deleted;
        const bool removed = st.worker.call("sim_study_delete", {{"doc_id", s.part}, {"study_id", a}},
                                            deleted, error, 15000);
        if (!uxCheck("study_identity_native_delete", removed && deleted.is_object() &&
                     !deleted.contains("code") && deleted.contains("studies") &&
                     deleted["studies"].is_array() && deleted["studies"].size() == 2,
                     {{"response", deleted}, {"error", error}})) return;
        s.baseline["delete"] = deleted;
        // A real non-interaction metadata request holds the FIFO, making the
        // study-list callback outstanding while the real selected row changes.
        st.rpc.callCoalesced("sim_caps", nlohmann::json::object(),
            [&s](const core::RpcResult& result) {
                s.baseline["barrier"] = {{"ok", result.ok}, {"result", result.result}, {"error", result.err}};
            }, "uxquality-study-identity-barrier", 15000, 1500);
        sm->refresh(st);
        const bool pending = st.rpc.busy() && st.rpc.interactionBusy();
        const bool selected = sm->selectStudyById(st, b);
        if (!uxCheck("study_identity_selection_changes_while_list_outstanding",
                     pending && selected && sm->activeStudyId() == b,
                     {{"pending", pending}, {"selected", sm->activeStudyId()},
                      {"from", c}, {"to", b}, {"native_delete", deleted}})) return;
        uxNext(4103, 0); return;
    }
    case 4103: {
        if (st.rpc.busy()) return;
        nlohmann::json actual;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, actual, error, 15000);
        auto* sm = st.simManager;
        const auto definition = sm ? sm->activeStudyDefinition() : nlohmann::json();
        const auto barrier = s.baseline.value("barrier", nlohmann::json::object());
        const std::string b = s.baseline.value("b", std::string());
        const std::string c = s.baseline.value("c", std::string());
        const bool correctOrder = actual.is_object() && actual.contains("studies") &&
            actual["studies"].is_array() && actual["studies"].size() == 2 &&
            actual["studies"][0].value("id", "") == b && actual["studies"][1].value("id", "") == c;
        if (!uxCheck("study_identity_preserved_after_refresh",
                     listed && barrier.value("ok", false) && correctOrder && sm && sm->studyCount() == 2 &&
                     sm->activeStudyId() == b && definition.is_object() &&
                     definition.value("id", "") == b,
                     {{"native", actual}, {"barrier", barrier}, {"definition", definition},
                      {"selected", sm ? sm->activeStudyId() : ""}, {"error", error}})) return;
        sm->configureActive(st, 0.73f, "");
        uxNext(4104, 0); return;
    }
    case 4104: {
        if (st.rpc.busy()) return;
        nlohmann::json actual;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, actual, error, 15000);
        const std::string b = s.baseline.value("b", std::string());
        const std::string c = s.baseline.value("c", std::string());
        nlohmann::json selected, other;
        if (actual.is_object() && actual.contains("studies") && actual["studies"].is_array())
            for (const auto& study : actual["studies"]) {
                if (study.is_object() && study.value("id", "") == b) selected = study;
                if (study.is_object() && study.value("id", "") == c) other = study;
            }
        if (!uxCheck("study_identity_edit_targets_selected_study",
                     listed && selected.is_object() && other.is_object() &&
                     selected.contains("mesh_fineness") && selected["mesh_fineness"].is_number() &&
                     std::abs(selected["mesh_fineness"].get<double>() - 0.73) < 1e-5 &&
                     other == s.baseline["delete"]["studies"][1] &&
                     st.simManager && st.simManager->activeStudyId() == b,
                     {{"native", actual}, {"selected", b}, {"other", c}, {"error", error}})) return;
        uxRegressionDone("study_identity", 4200); return;
    }
    case 4200: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        st.suppressToasts = false;
        if (!uxCheck("sketch3d_cancel_new_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        const auto built = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Sweep profile"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", nlohmann::json::array({
                    {{"id", "e1"}, {"type", "circle"}, {"center", {0, 0}}, {"radius", 2.0},
                     {"construction", false}}
                })}, {"constraints", nlohmann::json::array()}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "sketch3d"}, {"name", "Sweep path"},
                {"params", {{"entities", nlohmann::json::array({
                    {{"id", "e1"}, {"type", "line"}, {"p1", {0, 0, 0}}, {"p2", {0, 0, 15}},
                     {"construction", false}}
                })}, {"constraints", nlohmann::json::array()}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "sweep"}, {"name", "Downstream sweep"},
                {"params", {{"mode", "boss"}}},
                {"refs", {{"profile", nlohmann::json::array({{{"kind", "region"}, {"sketch", "$0"}}})},
                          {"path", "$1"}}}}}}
        }));
        s.box = built.id_map.is_object() ? built.id_map.value("$0", std::string()) : "";
        s.secondary = built.id_map.is_object() ? built.id_map.value("$1", std::string()) : "";
        s.feature = built.id_map.is_object() ? built.id_map.value("$2", std::string()) : "";
        const bool loaded = built.ok && !built.aicm_path.empty() && st.loadDocMesh(built.aicm_path, error);
        s.baseline = {{"tree", st.docMirror.tree()}, {"mass", uxMass(st)}};
        if (!uxCheck("sketch3d_cancel_fixture", loaded && !s.box.empty() && !s.secondary.empty() &&
                     !s.feature.empty() && uxSolid(s.baseline["mass"]) &&
                     st.sketch3dMode->enterForFeature(st, s.secondary),
                     {{"tree", built.tree}, {"status", built.feature_status},
                      {"error", built.error_message}, {"mesh_error", error}})) return;
        s.baseline["framing_wheels"] = 0;
        s.baseline["framing_ticks"] = 0;
        uxNext(42001, 8); return;
    }
    case 42001: {
        if (ui::cameraAnimating()) return;
        ImVec2 lo, hi;
        if (!ui::viewportClearRect(lo, hi)) return;
        const float targets[][3] = {{8, 7, 0}, {8, -7, 0}, {-8, -7, 0},
                                    {8, -4, 0}, {11, -4, 0}};
        bool visible = true;
        for (const auto& target : targets) {
            ImVec2 point;
            visible = sceneShotPoint(st, target, point) && visible;
        }
        const int wheels = s.baseline.value("framing_wheels", 0);
        if (visible || wheels >= 32) {
            if (!uxCheck("sketch3d_fixture_gestures_in_view", visible,
                         {{"wheel_events", wheels}, {"zoom", st.zoom},
                          {"clear_rect", {lo.x, lo.y, hi.x, hi.y}}})) return;
            uxNext(4201, 2); return;
        }
        // Hover the viewport before each real wheel event, away from the sketch status overlay.
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent((lo.x + hi.x) * 0.5f, lo.y + (hi.y - lo.y) * 0.55f);
        const int ticks = s.baseline.value("framing_ticks", 0);
        s.baseline["framing_ticks"] = ticks + 1;
        if (ticks % 5 == 2) {
            io.AddMouseWheelEvent(0.0f, -1.0f);
            s.baseline["framing_wheels"] = wheels + 1;
        }
        return;
    }
    case 4201:
        if (!uxCheck("sketch3d_point_tool_armed",
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_construction") &&
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_point"), {})) return;
        uxNext(4202, 0); return;
    case 4202: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) uxNext(4203, 3);
            return;
        }
        const float world[3] = {8.0f, 7.0f, 0.0f};
        ImVec2 point;
        if (!uxCheck("sketch3d_point_visible", sceneShotPoint(st, world, point),
                     {{"world", {world[0], world[1], world[2]}}})) return;
        if (s.input.click(point)) uxNext(4203, 3);
        return;
    }
    case 4203: {
        const auto* sketch = uxFeature(st, s.secondary);
        const auto entities = sketch && sketch->contains("params")
            ? (*sketch)["params"].value("entities", nlohmann::json::array()) : nlohmann::json::array();
        bool point = false;
        if (entities.is_array())
            for (const auto& entity : entities)
                point = point || (entity.is_object() && entity.value("type", "") == "point" &&
                                  entity.value("construction", false));
        if (!uxCheck("sketch3d_accepted_viewport_edit", point && entities.size() == 2,
                     {{"feature", sketch ? *sketch : nlohmann::json()},
                      {"revision", st.docMirror.revision()}})) return;
        s.baseline["accepted_tree"] = st.docMirror.tree();
        s.baseline["accepted_revision"] = st.docMirror.revision();
        if (s.sketchForeign) { uxNext(4251, 0); return; }
        uxNext(4204, 0); return;
    }
    case 4204:
        if (!uxCheck("sketch3d_line_tool_armed",
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_construction") &&
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_line"), {})) return;
        uxNext(4205, 0); return;
    case 4205:
    case 4206: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) uxNext(s.step == 4205 ? 4206 : 4207, 0);
            return;
        }
        const float first[3] = {8.0f, -4.0f, 0.0f};
        const float second[3] = {11.0f, -4.0f, 0.0f};
        const float* world = s.step == 4205 ? first : second;
        ImVec2 point;
        if (!uxCheck(s.step == 4205 ? "sketch3d_line_start_visible" : "sketch3d_line_end_visible",
                     sceneShotPoint(st, world, point), {{"world", {world[0], world[1], world[2]}}}))
            return;
        if (s.input.click(point)) uxNext(s.step == 4205 ? 4206 : 4207, 0);
        return;
    }
    case 4207: {
        nlohmann::json toasts = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.msg.find("WARNING:") != std::string::npos &&
                    toast.msg.find(s.feature) != std::string::npos) toasts.push_back(toast.msg);
        }
        const auto& tree = st.docMirror.tree();
        if (!uxCheck("sketch3d_editor_keeps_change_and_rolls_back",
                     st.sketch3dMode->active() && !toasts.empty() &&
                     st.docMirror.revision() == s.baseline["accepted_revision"].get<int>() + 1 &&
                     tree.value("rollback_after", std::string()) == s.secondary &&
                     uxFeature(st, s.feature) != nullptr,
                     {{"toasts", toasts}, {"tree", tree},
                      {"revision", st.docMirror.revision()}})) return;
        shoot("sketch3d_auto_rollback"); uxNext(4208); return;
    }
    case 4208:
        if (!uxCheck("sketch3d_cancel_command",
                     st.sketch3dMode->onRibbonCommand(st, "sketch3d_cancel"), {})) return;
        uxNext(4209, 4); return;
    case 4209: {
        const auto& tree = st.docMirror.tree();
        const auto mass = uxMass(st);
        if (!uxCheck("sketch3d_cancel_restores_checkpoint",
                     !st.sketch3dMode->active() && tree.is_object() && tree.contains("features") &&
                     s.baseline["tree"].contains("features") &&
                     tree["features"] == s.baseline["tree"]["features"] && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) -
                              s.baseline["mass"].value("volume_mm3", 0.0)) < 1e-6,
                     {{"before", s.baseline["tree"]}, {"after", tree},
                      {"before_mass", s.baseline["mass"]}, {"after_mass", mass}})) return;
        uxRegressionDone("sketch3d_cancel", 4250); return;
    }
    case 4250:
        s.sketchForeign = true;
        uxNext(4200, 0); return;
    case 4251: {
        const int before = st.docMirror.revision();
        nlohmann::json foreign;
        const bool applied = st.worker.call("doc_apply_ops",
            {{"doc_id", st.docMirror.docId()}, {"base_revision", before},
             {"ops", nlohmann::json::array({
                {{"op", "edit_feature"}, {"id", s.box},
                 {"params", {{"entities", nlohmann::json::array({
                     {{"id", "e1"}, {"type", "circle"}, {"center", {0, 0}},
                      {"radius", 2.5}, {"construction", false}}
                 })}}}}
             })}}, foreign, error, 60000);
        if (!uxCheck("sketch3d_foreign_real_edit", applied && foreign.is_object() &&
                     !foreign.contains("code") && !foreign.contains("rejected_tree") &&
                     foreign.value("revision", -1) == before + 1 &&
                     st.docMirror.revision() == before,
                     {{"response", foreign}, {"mirror_revision", st.docMirror.revision()},
                      {"error", error}})) return;
        s.baseline["foreign_revision"] = foreign["revision"];
        s.baseline["foreign_tree"] = foreign.value("tree", nlohmann::json::object());
        uxNext(4252, 0); return;
    }
    case 4252: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) uxNext(4253, 3);
            return;
        }
        const float world[3] = {8.0f, -7.0f, 0.0f};
        ImVec2 point;
        if (!uxCheck("sketch3d_foreign_stale_point_visible", sceneShotPoint(st, world, point),
                     {{"world", {world[0], world[1], world[2]}}})) return;
        s.input.click(point); return;
    }
    case 4253: {
        const auto* profile = uxFeature(st, s.box);
        nlohmann::json toasts = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.msg.find("changed externally") != std::string::npos ||
                    toast.msg.find("Add entity:") != std::string::npos)
                    toasts.push_back(toast.msg);
        }
        if (!uxCheck("sketch3d_foreign_stale_edit_refused",
                     st.sketch3dMode->active() && !toasts.empty() && profile &&
                     st.docMirror.revision() == s.baseline["foreign_revision"] &&
                     st.docMirror.tree().value("features", nlohmann::json()) ==
                         s.baseline["foreign_tree"].value("features", nlohmann::json()),
                     {{"toasts", toasts}, {"tree", st.docMirror.tree()},
                      {"foreign_tree", s.baseline["foreign_tree"]}})) return;
        if (!uxCheck("sketch3d_foreign_fresh_point_tool",
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_point"), {})) return;
        uxNext(4254, 0); return;
    }
    case 4254: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) uxNext(4255, 3);
            return;
        }
        const float world[3] = {-8.0f, -7.0f, 0.0f};
        ImVec2 point;
        if (!uxCheck("sketch3d_foreign_fresh_point_visible", sceneShotPoint(st, world, point),
                     {{"world", {world[0], world[1], world[2]}}})) return;
        s.input.click(point); return;
    }
    case 4255: {
        const auto* sketch = uxFeature(st, s.secondary);
        const auto entities = sketch && sketch->contains("params")
            ? (*sketch)["params"].value("entities", nlohmann::json::array()) : nlohmann::json::array();
        int points = 0;
        if (entities.is_array())
            for (const auto& entity : entities)
                if (entity.is_object() && entity.value("type", "") == "point") ++points;
        if (!uxCheck("sketch3d_foreign_fresh_edit_accepted", points == 2 &&
                     st.docMirror.revision() > s.baseline["foreign_revision"],
                     {{"feature", sketch ? *sketch : nlohmann::json()},
                      {"revision", st.docMirror.revision()}})) return;
        s.baseline["after_fresh"] = st.docMirror.tree();
        s.baseline["fresh_revision"] = st.docMirror.revision();
        if (!uxCheck("sketch3d_foreign_later_line_tool",
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_construction") &&
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_line"), {})) return;
        uxNext(42551, 0); return;
    }
    case 42551:
    case 42552: {
        if (s.input.phase) {
            if (s.input.click(s.input.point)) uxNext(s.step == 42551 ? 42552 : 42553, 0);
            return;
        }
        const float first[3] = {8.0f, -4.0f, 0.0f};
        const float second[3] = {11.0f, -4.0f, 0.0f};
        const float* world = s.step == 42551 ? first : second;
        ImVec2 point;
        if (!uxCheck(s.step == 42551 ? "foreign_line_start_visible" : "foreign_line_end_visible",
                     sceneShotPoint(st, world, point), {{"world", {world[0], world[1], world[2]}}}))
            return;
        s.input.click(point); return;
    }
    case 42553: {
        const auto& current = st.docMirror.tree();
        nlohmann::json feedback = nlohmann::json::array();
        {
            std::lock_guard<std::mutex> lock(st.toastsMtx);
            for (const auto& toast : st.toasts)
                if (toast.msg.find("WARNING:") != std::string::npos &&
                    toast.msg.find(s.feature) != std::string::npos) feedback.push_back(toast.msg);
        }
        if (!uxCheck("sketch3d_foreign_later_auto_rollback",
                     !feedback.empty() &&
                     st.docMirror.revision() == s.baseline["fresh_revision"].get<int>() + 1 &&
                     current.value("rollback_after", std::string()) == s.secondary &&
                     uxFeature(st, s.feature) != nullptr,
                     {{"feedback", feedback}, {"tree", current}})) return;
        s.baseline["after_rollback"] = current;
        if (!uxCheck("sketch3d_foreign_cancel_command",
                     st.sketch3dMode->onRibbonCommand(st, "sketch3d_cancel"), {})) return;
        uxNext(4256, 4); return;
    }
    case 4256: {
        const auto& tree = st.docMirror.tree();
        if (!uxCheck("sketch3d_foreign_cancel_keeps_both_writers",
                     !st.sketch3dMode->active() && tree.is_object() && tree.contains("features") &&
                     tree == s.baseline["after_rollback"],
                     {{"tree", tree}, {"foreign", s.baseline["foreign_tree"]},
                      {"after_rollback", s.baseline["after_rollback"]}})) return;
        uxRegressionDone("sketch3d_foreign", 4300); return;
    }
    case 4270: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("regions_new_part", st.docMirror.newPart(st.worker, error), {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        nlohmann::json circles = nlohmann::json::array();
        auto circle = [&](double x, double y, double radius) {
            circles.push_back({{"type", "circle"}, {"id", "e" + std::to_string(circles.size() + 1)},
                               {"center", {x, y}}, {"radius", radius}, {"construction", false}});
        };
        // A perforated ring and an island inside the central hole. The canvas
        // should show through every hole, with no diagonal seams on the ring.
        circle(0, 0, 26);
        circle(0, 0, 9);
        circle(0, 0, 4);
        for (int i = 0; i < 12; ++i) {
            const double angle = i * std::acos(-1.0) / 6;
            circle(18 * std::cos(angle), 18 * std::sin(angle), 3);
        }
        const auto made = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Bolt circle"},
                {"params", {{"entities", circles}, {"constraints", nlohmann::json::array()}}},
                {"refs", {{"plane", "plane.top"}}}}}}
        }));
        s.feature = made.id_map.is_object() ? made.id_map.value("$0", std::string()) : "";
        if (!made.aicm_path.empty()) st.loadDocMesh(made.aicm_path, error);
        if (!uxCheck("regions_open_sketch", made.ok && !s.feature.empty() &&
                     st.sketchMode->enterForFeature(st, s.feature), {{"error", made.error_message}})) return;
        uxNext(4271, 10); return;
    }
    case 4271: {
        if (ui::cameraAnimating() || st.rpc.busy() || st.rebuildsInFlight) return;
        nlohmann::json result;
        const bool queried = st.worker.call("doc_sketch_regions",
            {{"doc_id", st.docMirror.docId()}, {"sketch", s.feature}}, result, error);
        int material = 0;
        if (queried && result.contains("regions"))
            for (const auto& region : result["regions"]) material += region.value("is_material", false);
        const auto& io = ImGui::GetIO();
        if (!uxCheck("regions_perforated_ring", st.sketchMode->active() && queried &&
                     result["regions"].size() == 15 && material == 2,
                     {{"error", error}, {"material", material}, {"frame_vertices", io.MetricsRenderVertices},
                      {"frame_indices", io.MetricsRenderIndices}})) return;
        uxRegressionDone("sketch_regions", 0); return;
    }
    case 4300:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Study lifecycle fixture")) return;
        s.part = st.docMirror.docId();
        st.activeWorkspace = AppState::Workspace::Simulate;
        st.leftPaneTab = AppState::LP_Simulation;
        st.ribbonTab = AppState::RT_Simulation;
        uxNext(4301, 8); return;
    case 4301: {
        if (st.rpc.busy() || !st.simManager) return;
        const auto available = ui::commandAvailability("sim_new_static", ui::commandContext(st));
        if (!uxCheck("study_metadata_initial_availability", available.enabled && st.ribbonDispatch,
                     {{"reason", available.reason ? available.reason : ""}})) return;
        st.rpc.callCoalesced("sim_caps", nlohmann::json::object(),
            [&s](const core::RpcResult& result) {
                s.baseline["metadata"] = {{"ok", result.ok}, {"result", result.result}, {"error", result.err}};
            }, "uxquality-study-metadata-barrier", 15000, 1800);
        const auto during = ui::commandAvailability("sim_new_static", ui::commandContext(st));
        if (!uxCheck("study_metadata_remains_nonblocking",
                     st.rpc.busy() && !st.rpc.interactionBusy() && during.enabled,
                     {{"reason", during.reason ? during.reason : ""}})) return;
        st.ribbonDispatch("sim_new_static");
        if (!uxCheck("study_metadata_real_creation_queued", st.rpc.interactionBusy(),
                     {{"rpc_busy", st.rpc.busy()}, {"interaction_busy", st.rpc.interactionBusy()}}))
            return;
        uxNext(43011, 0); return;
    }
    case 43011: {
        if (st.rpc.busy()) return;
        nlohmann::json actual;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, actual, error, 15000);
        if (!uxCheck("study_metadata_real_creation", listed && actual.is_object() &&
                     actual.contains("studies") && actual["studies"].is_array() &&
                     actual["studies"].size() == 1 && actual["studies"][0].value("type", "") == "static",
                     {{"native", actual}, {"error", error}})) return;
        s.baseline["static"] = actual["studies"][0];
        uxNext(4302, 0); return;
    }
    case 4302:
        if (st.rpc.busy()) return;
        if (uxClickRail("##sim_tabstrip", "simE")) uxNext(43021, 4);
        return;
    case 43021: {
        if (!uxCheck("study_real_explorer_selected",
                     st.simSidebarTab == 0 && shotItem("##fx_search", true, "##sim_body") != nullptr,
                     {{"windows", ui::audit::observedWindows()}})) return;
        s.baseline["selected_before_external"] = st.simManager->activeStudyId();
        if (!uxCheck("study_external_discovery_starts_on_static",
                     s.baseline["selected_before_external"] == s.baseline["static"]["id"],
                     {{"selected", s.baseline["selected_before_external"]},
                      {"static", s.baseline["static"]}})) return;
        nlohmann::json added;
        const bool ok = st.worker.call("sim_study_add",
            {{"doc_id", s.part}, {"study", {{"type", "modal"}, {"name", "External modal"}}}},
            added, error, 15000);
        if (!uxCheck("study_external_modal_added", ok && added.is_object() &&
                     !added.contains("code") && !added.value("study_id", std::string()).empty(),
                     {{"response", added}, {"error", error}})) return;
        s.baseline["modal"] = added["study_id"];
        s.baseline["native_after_add"] = added["studies"];
        st.rpc.callCoalesced("sim_caps", nlohmann::json::object(),
            [&s](const core::RpcResult& result) {
                s.baseline["list_barrier"] = {{"ok", result.ok}, {"result", result.result}, {"error", result.err}};
            }, "uxquality-study-list-barrier", 15000, 5000);
        st.simManager->markStudiesStale();
        const auto modal = ui::commandAvailability("sim_modal_options", ui::commandContext(st));
        if (!uxCheck("study_stale_is_unknown_not_absent",
                     !modal.enabled && modal.reason &&
                     std::string(modal.reason) != "Create a modal study first.",
                     {{"reason", modal.reason ? modal.reason : ""}, {"native", added},
                      {"explorer_visible", shotItem("##fx_search", true, "##sim_body") != nullptr}})) return;
        uxNext(4303, 8); return;
    }
    case 4303: {
        const auto create = ui::commandAvailability("sim_new_static", ui::commandContext(st));
        if (!uxCheck("study_hidden_refresh_and_pending_availability",
                     shotItem("##fx_search", true, "##sim_body") && st.rpc.busy() &&
                     st.rpc.interactionBusy() && !create.enabled && create.reason,
                     {{"rpc_busy", st.rpc.busy()}, {"interaction_busy", st.rpc.interactionBusy()},
                      {"reason", create.reason ? create.reason : ""}})) return;
        st.ribbonDispatch("sim_new_picker");
        uxNext(4304, 5); return;
    }
    case 4304: {
        if (!uxCheck("study_pending_picker_stays_open", st.rpc.interactionBusy() &&
                     ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel),
                     {{"windows", ui::audit::observedWindows()}})) return;
        bool found = false;
        for (const auto& observed : ui::audit::observedWindows()) {
            const std::string name = observed.value("window", std::string());
            if (name.find("##kit_picker_list") == std::string::npos) continue;
            ImGuiWindow* window = ImGui::FindWindowByName(name.c_str());
            if (!window) continue;
            const int group = 0, item = 0; // Structural -> Static in the real picker order.
            ImGuiID id = ImHashData(&group, sizeof(group), window->ID);
            id = ImHashData(&item, sizeof(item), id);
            id = ImHashStr("row", 0, id);
            id = ImHashStr("##kit_rowhit", 0, id);
            if (ui::audit::observedItemById(id, name, s.fieldObservation)) { found = true; break; }
        }
        if (!uxCheck("study_pending_static_picker_row_disabled", found &&
                     s.fieldObservation.value("visible", false) &&
                     !s.fieldObservation.value("enabled", true),
                     {{"item", found ? s.fieldObservation : nlohmann::json()},
                      {"windows", ui::audit::observedWindows()}})) return;
        shoot("study_pending_disabled_picker"); uxNext(4305, 0); return;
    }
    case 4305:
        if (uxTryActivate("disabled-study-picker", "Static", nullptr,
                          [&]() { return &s.fieldObservation; }, true, false, 0,
                          "click disabled study picker row")) uxNext(4306, 0);
        return;
    case 4306: {
        nlohmann::json actual;
        const bool listed = st.worker.call("sim_study_list", {{"doc_id", s.part}}, actual, error, 15000);
        st.ribbonDispatch("sim_new_static");
        nlohmann::json afterDispatch;
        const bool listedAfter = st.worker.call("sim_study_list", {{"doc_id", s.part}},
                                                afterDispatch, error, 15000);
        const bool pickerOpen = ImGui::IsPopupOpen(nullptr,
            ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
        if (!uxCheck("study_pending_disabled_gestures_do_not_create",
                     listed && listedAfter && pickerOpen && actual.is_object() && afterDispatch.is_object() &&
                     actual.value("studies", nlohmann::json()) == s.baseline["native_after_add"] &&
                     afterDispatch.value("studies", nlohmann::json()) == s.baseline["native_after_add"],
                     {{"after_pointer", actual}, {"after_dispatch", afterDispatch},
                      {"picker_open", pickerOpen}, {"error", error}}))
            return;
        uxNext(4307, 0); return;
    }
    case 4307:
        if (st.rpc.busy()) return;
        // The disabled picker remains open after its real row click. Dismiss it as a
        // user would before selecting the Explorer rail; otherwise ImGui consumes the
        // outside click solely to close the popup.
        if (s.input.key(ImGuiKey_Escape)) uxNext(43071, 0);
        return;
    case 43071:
        if (!uxCheck("study_picker_escape_dismissed",
                     !ImGui::IsPopupOpen(nullptr,
                         ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel),
                     {{"windows", ui::audit::observedWindows()}})) return;
        uxNext(43072, 0); return;
    case 43072:
        if (uxClickRail("##sim_tabstrip", "simE")) uxNext(4308, 8);
        return;
    case 4308: {
        const auto modal = ui::commandAvailability("sim_modal_options", ui::commandContext(st));
        const std::string selected = st.simManager ? st.simManager->activeStudyId() : "";
        if (!uxCheck("study_external_modal_usable_with_manager_hidden",
                     st.simSidebarTab == 0 && shotItem("##fx_search", true, "##sim_body") &&
                     modal.enabled && selected == s.baseline["selected_before_external"] &&
                     s.baseline.value("list_barrier", nlohmann::json::object()).value("ok", false),
                     {{"modal", s.baseline["modal"]}, {"selected", selected},
                      {"sidebar", st.simSidebarTab}, {"reason", modal.reason ? modal.reason : ""},
                      {"barrier", s.baseline["list_barrier"]}})) return;
        uxNext(43081, 0); return;
    }
    case 43081:
        if (uxClick("Modal", "##RibbonBar")) uxNext(43082, 4);
        return;
    case 43082: {
        const auto modal = ui::commandAvailability("sim_modal_options", ui::commandContext(st));
        const auto* item = uxRibbonItem("sim_modal_options");
        if (!uxCheck("study_external_modal_real_control",
                     st.simSidebarTab == 0 && st.simManager &&
                     st.simManager->activeStudyId() == s.baseline["selected_before_external"] &&
                     modal.visible && modal.enabled && item && item->value("visible", false),
                     {{"reason", modal.reason ? modal.reason : ""},
                      {"item", item ? *item : nlohmann::json()}})) return;
        uxNext(43083, 0); return;
    }
    case 43083:
        if (uxClickItem("sim_modal_options", "##RibbonBar",
                        [&]() { return uxRibbonItem("sim_modal_options"); }))
            uxNext(43084, 8);
        return;
    case 43084: {
        const auto definition = st.simManager ? st.simManager->activeStudyDefinition() : nlohmann::json();
        const auto* modes = uxModalModesItem();
        if (!uxCheck("study_external_modal_setup_targets_discovered_study",
                     st.simSidebarTab == 1 && st.simManager &&
                     st.simManager->activeStudyId() == s.baseline["modal"] &&
                     definition.is_object() && definition.value("id", std::string()) == s.baseline["modal"] &&
                     definition.value("type", std::string()) == "modal" &&
                     modes && modes->value("visible", false) && modes->value("enabled", false),
                     {{"definition", definition}, {"sidebar", st.simSidebarTab},
                      {"field", modes ? *modes : nlohmann::json()}})) return;
        uxRegressionDone("study_lifecycle", 4400); return;
    }
    case 4370: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("fitted_new_part", st.docMirror.newPart(st.worker, error), {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        // Four closed profiles. Each curved edge can be picked well away
        // from the closing segment and from the spline control polygon.
        const auto entities = nlohmann::json::array({
            {{"id","e1"}, {"type","ellipse_arc"}, {"center",{-15,5}}, {"rx",10}, {"ry",8},
             {"rot",0}, {"a0",0}, {"a1",180}},
            {{"id","e2"}, {"type","line"}, {"p1",{-25,5}}, {"p2",{-5,5}}},
            {{"id","e3"}, {"type","parabola"}, {"vertex",{15,5}}, {"focus",{15,8.125}},
             {"t0",-10}, {"t1",10}},
            {{"id","e4"}, {"type","line"}, {"p1",{5,13}}, {"p2",{25,13}}},
            {{"id","e5"}, {"type","conic"}, {"p0",{-25,-14}}, {"p1",{-5,-14}},
             {"apex",{-15,2}}, {"rho",0.5}},
            {{"id","e6"}, {"type","line"}, {"p1",{-5,-14}}, {"p2",{-25,-14}}},
            {{"id","e7"}, {"type","style_spline"}, {"points",{{5,-14},{5,-2},{25,-2},{25,-14}}}},
            {{"id","e8"}, {"type","line"}, {"p1",{25,-14}}, {"p2",{5,-14}}},
            // An open arc whose end is dragged below.
            {{"id","e9"}, {"type","ellipse_arc"}, {"center",{0,22}}, {"rx",8}, {"ry",4},
             {"rot",0}, {"a0",0}, {"a1",90}}
        });
        const auto made = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Fitted curves"},
                {"params", {{"entities", entities}, {"constraints", nlohmann::json::array()}}},
                {"refs", {{"plane", "plane.top"}}}}}}
        }));
        s.feature = made.id_map.is_object() ? made.id_map.value("$0", std::string()) : "";
        if (!made.aicm_path.empty()) st.loadDocMesh(made.aicm_path, error);
        if (!uxCheck("fitted_open_sketch", made.ok && !s.feature.empty() &&
                     st.sketchMode->enterForFeature(st, s.feature), {{"error", made.error_message}})) return;
        uxNext(4371, 12); return;
    }
    case 4371:
        // Background metadata (models, prompt baseline) does not affect the sketch.
        if (ui::cameraAnimating() || st.rpc.interactionBusy() || st.rebuildsInFlight) return;
        shoot("sketch_fitted_curves");
        uxNext(4372, 1); return;
    case 4372: case 4373: case 4374: case 4375: {
        const float midpoints[][3] = {{-15,13,0}, {15,5,0}, {-15,-6,0}, {15,-5,0}};
        const int i = s.step - 4372;
        ImVec2 screen;
        if (!sceneShotPoint(st, midpoints[i], screen)) {
            uxCheck("fitted_curve_in_view", false, {{"curve", i}}); return;
        }
        if (!s.input.click(screen)) return;
        const bool copied = st.sketchMode->sketchCopySelection(st);
        const auto selected = copied ? st.clipboard.payload.at("entities") : nlohmann::json::array();
        const auto id = "e" + std::to_string(2 * i + 1);
        if (!uxCheck("fitted_pick_" + id, copied && selected.size() == 1 && selected[0].at("id") == id,
                     {{"x", screen.x}, {"y", screen.y}, {"selected", selected}})) return;
        if (!uxCheck("fitted_copy_anchor_" + id,
                     std::abs(st.clipboard.copyOriginU - (i % 2 ? 5 : -25)) < 1e-3 &&
                     std::abs(st.clipboard.copyOriginV - (i < 2 ? 5 : -14)) < 1e-3,
                     {{"u", st.clipboard.copyOriginU}, {"v", st.clipboard.copyOriginV}})) return;
        st.sketchMode->clearEntitySelection();
        uxNext(s.step + 1, 1); return;
    }
    case 4376: {
        // Drag the open arc's end along the ellipse. Only its end angle may change.
        const float a = 135.0f * 3.14159265f / 180.0f;
        const float from[3] = {0, 26, 0}, to[3] = {8 * std::cos(a), 22 + 4 * std::sin(a), 0};
        ImVec2 p0, p1;
        if (!sceneShotPoint(st, from, p0) || !sceneShotPoint(st, to, p1)) {
            uxCheck("fitted_drag_in_view", false, {}); return;
        }
        // Hold at the target until its drag sample has landed (a held cursor
        // queues nothing new), then release; the release commits that sample.
        constexpr int moves = 12;
        auto& io = ImGui::GetIO();
        const int k = s.input.phase;
        const float t = std::clamp(float(k - 1) / moves, 0.0f, 1.0f);
        io.AddMousePosEvent(p0.x + (p1.x - p0.x) * t, p0.y + (p1.y - p0.y) * t);
        if (k == 1) io.AddMouseButtonEvent(0, true);
        if (k == moves + 4 && st.rpc.interactionBusy()) return;
        if (k == moves + 4) io.AddMouseButtonEvent(0, false);
        if (++s.input.phase < moves + 8) return;
        s.input.phase = 0;
        uxNext(4377, 12); return;
    }
    case 4377: {
        if (st.rpc.interactionBusy() || st.rebuildsInFlight) return;
        nlohmann::json arc;
        for (const auto& f : st.docMirror.tree().value("features", nlohmann::json::array()))
            if (f.value("id", std::string()) == s.feature)
                for (const auto& e : f.at("params").at("entities"))
                    if (e.value("id", std::string()) == "e9") arc = e;
        const bool moved = arc.is_object() &&
            std::abs(arc.at("center")[0].get<double>()) < 1e-6 &&
            std::abs(arc.at("center")[1].get<double>() - 22) < 1e-6 &&
            std::abs(arc.at("rx").get<double>() - 8) < 1e-6 &&
            std::abs(arc.at("ry").get<double>() - 4) < 1e-6 &&
            std::abs(arc.at("a0").get<double>()) < 1e-6 &&
            std::abs(arc.at("a1").get<double>() - 135) < 5;
        // The commit reaches the document a moment after the release, later on a busy machine.
        if (!moved && pipingNow() - s.stepStart < 20.0) return;
        if (!uxCheck("fitted_end_drag_keeps_shape", moved, {{"arc", arc}})) return;
        shoot("sketch_fitted_end_drag");
        uxNext(4378, 1); return;
    }
    case 4378:
        uxRegressionDone("sketch_fitted", 0); return;
    case 4380: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("picking_new_part", st.docMirror.newPart(st.worker, error), {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        // A center rectangle with a circle tangent to the horizontal axis, plus a short line and
        // an open arc: badges crowd the corners and the origin, and small targets sit near big ones.
        const auto entities = nlohmann::json::array({
            {{"id","e1"}, {"type","line"}, {"p1",{-40,-28}}, {"p2",{40,-28}}},
            {{"id","e2"}, {"type","line"}, {"p1",{40,-28}}, {"p2",{40,28}}},
            {{"id","e3"}, {"type","line"}, {"p1",{40,28}}, {"p2",{-40,28}}},
            {{"id","e4"}, {"type","line"}, {"p1",{-40,28}}, {"p2",{-40,-28}}},
            {{"id","e5"}, {"type","line"}, {"p1",{-40,-28}}, {"p2",{40,28}}, {"construction",true}},
            {{"id","e6"}, {"type","circle"}, {"center",{-12,9}}, {"radius",9}},
            {{"id","e7"}, {"type","line"}, {"p1",{20,-12}}, {"p2",{21.2,-12}}},
            {{"id","e8"}, {"type","arc"}, {"center",{12,-14}}, {"radius",5}, {"start",0}, {"end",90}, {"ccw",true}}
        });
        auto con = [](const char* id, const char* type, std::vector<std::string> refs) {
            return nlohmann::json{{"id", id}, {"type", type}, {"refs", std::move(refs)}};
        };
        const auto constraints = nlohmann::json::array({
            con("c1", "coincident", {"e1.p2", "e2.p1"}), con("c2", "coincident", {"e2.p2", "e3.p1"}),
            con("c3", "coincident", {"e3.p2", "e4.p1"}), con("c4", "coincident", {"e4.p2", "e1.p1"}),
            con("c5", "coincident", {"e5.p1", "e1.p1"}), con("c6", "coincident", {"e5.p2", "e3.p1"}),
            con("c7", "horizontal", {"e1"}), con("c8", "vertical", {"e2"}),
            con("c9", "horizontal", {"e3"}), con("c10", "vertical", {"e4"}),
            con("c11", "midpoint", {"origin", "e5"}), con("c12", "tangent", {"e6", "axis.h"})
        });
        const auto made = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Picking"},
                {"params", {{"entities", entities}, {"constraints", constraints}}},
                {"refs", {{"plane", "plane.top"}}}}}}
        }));
        s.feature = made.id_map.is_object() ? made.id_map.value("$0", std::string()) : "";
        if (!made.aicm_path.empty()) st.loadDocMesh(made.aicm_path, error);
        if (!uxCheck("picking_open_sketch", made.ok && !s.feature.empty() &&
                     st.sketchMode->enterForFeature(st, s.feature), {{"error", made.error_message}})) return;
        s.baseline = {{"pick", 0}, {"misses", nlohmann::json::array()}};
        ImGui::GetIO().AddMousePosEvent(-FLT_MAX, -FLT_MAX);
        uxNext(4381, 12); return;
    }
    case 4381:
        if (ui::cameraAnimating() || st.rpc.interactionBusy() || st.rebuildsInFlight) return;
        shoot("sketch_picking");
        uxNext(4382, 1); return;
    case 4382: {
        // No badge may cover a sketch curve, a datum axis or another badge.
        const float lines[][4] = {{-40,-28,40,-28}, {40,-28,40,28}, {40,28,-40,28}, {-40,28,-40,-28},
                                  {-40,-28,40,28}, {-40,0,40,0}, {0,-28,0,28}};
        std::vector<ImVec2> samples;
        auto sample = [&](float x, float y) {
            const float p[3] = {x, y, 0};
            ImVec2 q;
            if (sceneShotPoint(st, p, q)) samples.push_back(q);
        };
        for (const auto& l : lines)
            for (int i = 0; i <= 400; ++i)
                sample(l[0] + (l[2] - l[0]) * i / 400.0f, l[1] + (l[3] - l[1]) * i / 400.0f);
        for (int i = 0; i < 360; ++i)
            sample(-12 + 9 * std::cos(i * 0.0174533f), 9 + 9 * std::sin(i * 0.0174533f));
        const auto& badges = st.sketchMode->relationBadgeRects();
        nlohmann::json bad = nlohmann::json::array();
        for (size_t i = 0; i < badges.size(); ++i) {
            const auto& b = badges[i];
            for (const auto& q : samples)
                if (q.x > b.lo.x && q.x < b.hi.x && q.y > b.lo.y && q.y < b.hi.y) {
                    bad.push_back({{"badge", b.cid}, {"over_line_at", {q.x, q.y}}});
                    break;
                }
            for (size_t j = i + 1; j < badges.size(); ++j)
                if (b.lo.x < badges[j].hi.x && badges[j].lo.x < b.hi.x &&
                    b.lo.y < badges[j].hi.y && badges[j].lo.y < b.hi.y)
                    bad.push_back({{"badge", b.cid}, {"over_badge", badges[j].cid}});
        }
        s.baseline["badges"] = {{"count", badges.size()}, {"samples", samples.size()}, {"overlaps", bad}};
        uxNext(4383, 1); return;
    }
    case 4383: {
        // Offsets are logical pixels from the projected point, i.e. realistic near misses.
        struct Pick { const char* name; float x, y, dx, dy; const char* want; };
        static const Pick picks[] = {
            {"line_near_miss", 25, 28, 0, -9, "e3"},
            {"corner_point", 40, -28, 6, 6, "e1.p2"},
            {"circle_edge", -18.364f, 15.364f, 5, 5, "e6"},
            {"circle_center", -12, 9, 6, -6, "e6.center"},
            {"diagonal", 28, 19.6f, 0, 5, "e5"},
            {"short_line_body", 20.6f, -12, 0, 1, "e7"},
            {"arc_body", 15.536f, -10.464f, 3, -3, "e8"},
            {"axis_inside_profile", 0, -20, 3, 0, "axis.y"},
            {"arc_has_no_hidden_part", 12, -19, 0, 0, "e1,e2,e3,e4"},
            {"origin", 0, 0, 4, 4, "origin"},
        };
        const int i = s.baseline["pick"].get<int>();
        if (i == int(std::size(picks))) {
            const auto& badges = s.baseline["badges"];
            if (!uxCheck("picking_targets_and_badges", s.baseline["misses"].empty() &&
                         badges["overlaps"].empty() && badges["count"].get<int>() >= 6 &&
                         badges["samples"].get<int>() > 2500,
                         {{"misses", s.baseline["misses"]}, {"badges", badges}})) return;
            shoot("sketch_picking_selected");
            uxNext(4384, 1); return;
        }
        const auto& p = picks[i];
        const float world[3] = {p.x, p.y, 0};
        ImVec2 q;
        if (!sceneShotPoint(st, world, q)) {
            uxCheck("picking_in_view", false, {{"pick", p.name}}); return;
        }
        q.x += p.dx * ui::uiScale; q.y += p.dy * ui::uiScale;
        if (s.input.phase == 0) st.sketchMode->clearEntitySelection();
        if (!s.input.click(q)) return;
        auto got = st.sketchMode->selectedEntities();
        std::sort(got.begin(), got.end());
        std::string joined;
        for (const auto& id : got) joined += (joined.empty() ? "" : ",") + id;
        const auto& rel = st.sketchMode->selectedRelations();
        if (joined != p.want || !rel.empty())
            s.baseline["misses"].push_back({{"pick", p.name}, {"want", p.want}, {"got", joined},
                                            {"relations", rel}, {"at", {q.x, q.y}}});
        s.baseline["pick"] = i + 1;
        s.settle = 2; return;
    }
    case 4384: {
        // Clicking a badge selects its relation, even beside the line it belongs to.
        const auto& badges = st.sketchMode->relationBadgeRects();
        const auto it = std::find_if(badges.begin(), badges.end(),
                                     [](const auto& b) { return b.cid == "c9"; });
        if (s.input.phase == 0) {
            if (!uxCheck("picking_badge_present", it != badges.end(), {})) return;
            st.sketchMode->clearEntitySelection();
        }
        const ImVec2 at = it != badges.end()
            ? ImVec2((it->lo.x + it->hi.x) * 0.5f, (it->lo.y + it->hi.y) * 0.5f) : s.input.point;
        if (!s.input.click(at)) return;
        const auto& rel = st.sketchMode->selectedRelations();
        if (!uxCheck("picking_badge_selects_relation", rel.size() == 1 && rel[0] == "c9" &&
                     st.sketchMode->selectedEntities().empty(), {{"relations", rel}})) return;
        shoot("sketch_picking_badge");
        uxNext(4385, 1); return;
    }
    case 4385:
        uxRegressionDone("sketch_picking", 0); return;
    default:
        featureRecovery();
    }
}

}  // namespace scenario_detail
