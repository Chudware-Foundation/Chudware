#include "scenarios_ux_internal.h"
#include "../core/app_state.h"
#include "../render/splat_renderer.h"
#include "property_manager.h"
#include "sim_manager.h"
#include "ui_audit.h"
#include "layout.h"
#include "../render/id_pass.h"
#include "firmware/fw_workspace.h"
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <string>
#include <thread>
#include <tuple>

namespace scenario_detail {

void UxQualityFrame::properties() {
    auto& st = app;
    auto& s = shot;
    std::string error;
    switch (s.step) {
    case 3000:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Numeric escape fixture")) return;
        s.feature = s.box; s.baseline = current();
        if (!uxCheck("numeric_escape_editor", pm()->openForEdit(st, s.feature), {})) return;
        uxNext(3001); return;
    case 3001:
        if (uxTypeNumeric("box", "length", "12")) uxNext(3002, 0);
        return;
    case 3002:
        if (s.input.key(ImGuiKey_Escape)) uxNext(3003, 4);
        return;
    case 3003:
        if (!idle()) return;
        if (!uxCheck("numeric_escape_cancels_temporary_edit",
                     pm()->active() && std::abs(value("length") - 40.0) < 1e-6 &&
                     current() == s.baseline,
                     {{"before", s.baseline}, {"after", current()},
                      {"preview_error", pm()->previewError()}})) return;
        shoot("numeric_escape_form"); uxNext(3004); return;
    case 3004:
        if (clickOk()) uxNext(3005, 0);
        return;
    case 3005:
        if (!idle()) return;
        if (!uxCheck("numeric_escape_ok_keeps_original", !pm()->active() &&
                     std::abs(value("length") - 40.0) < 1e-6 && uxSolid(uxMass(st)),
                     {{"feature", current()}, {"status", st.docMirror.featureStatus()}})) return;
        uxRegressionDone("numeric_escape", 3100); return;

    case 3100:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Unit blur fixture")) return;
        s.feature = s.box;
        if (!uxCheck("unit_blur_editor", pm()->openForEdit(st, s.feature), {})) return;
        uxNext(3101); return;
    case 3101:
        if (uxTypeDim("box", "length", "2", true)) {
            // Toggle the real document setting while the MMGS text input owns its buffer.
            st.toggleUnits();
            uxNext(3102, 3);
        }
        return;
    case 3102:
        if (uxFieldClick("box", "width", "=##dim_txt")) uxNext(3103, 0);
        return;
    case 3103:
        if (!idle()) return;
        if (!uxCheck("unit_blur_commits_original_mm", pm()->active() && st.ips() &&
                     std::abs(value("length") - 2.0) < 1e-6,
                     {{"feature", current()}, {"preview_error", pm()->previewError()}})) return;
        uxNext(3104); return;
    case 3104:
        if (uxFieldClick("box", "length", "=##dim_txt")) uxNext(3105);
        return;
    case 3105:
        if (uxFieldClick("box", "length", "##dim")) uxNext(3106, 0);
        return;
    case 3106: {
        const auto* item = uxField("box", "length", "##dim");
        const ImGuiID id = item ? item->value("id", ImGuiID(0)) : 0;
        const auto* state = id ? ImGui::GetInputTextState(id) : nullptr;
        const std::string text = state && state->TextA.Data ? state->TextA.Data : "";
        double mm = 0.0;
        std::string parseError;
        const bool parsed = ui::pmParseDim(text, mm, parseError, false, 25.4);
        if (!uxCheck("unit_blur_reentered_text_matches_geometry",
                     item && id == ImGui::GetCurrentContext()->ActiveId && parsed &&
                     std::abs(mm - 2.0) < 0.002,
                     {{"text", text}, {"parsed_mm", mm}, {"error", parseError},
                      {"item", item ? *item : nlohmann::json()}, {"feature", current()}})) return;
        shoot("unit_blur_reentered"); uxNext(3107); return;
    }
    case 3107:
        if (s.input.key(ImGuiKey_End)) uxNext(3108, 0);
        return;
    case 3108:
        ImGui::GetIO().AddInputCharactersUTF8(" ");
        s.report["actions"].push_back({{"action", "append space to reentered dimension"}});
        uxNext(3109, 0); return;
    case 3109:
        if (clickOk()) uxNext(3110, 0);
        return;
    case 3110:
        if (!idle()) return;
        if (!uxCheck("unit_blur_reedit_does_not_reinterpret", !pm()->active() &&
                     std::abs(value("length") - 2.0) < 0.002 && uxSolid(uxMass(st)),
                     {{"feature", current()}, {"status", st.docMirror.featureStatus()}})) return;
        uxRegressionDone("units_blur", 3200); return;

    case 3200: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        const bool created = st.docMirror.newPart(st.worker, error);
        if (!uxCheck("atomic_cancel_empty_part", created, {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        s.part = st.docMirror.docId();
        if (!uxCheck("atomic_cancel_new_box_editor", pm()->openForCommand(st, "box"), {})) return;
        uxNext(3201); return;
    }
    case 3201:
        if (uxTypeDim("box", "length", "=ux_missing_variable", true)) uxNext(3202, 0);
        return;
    case 3202:
        if (clickOk()) uxNext(3203, 0);
        return;
    case 3203:
        if (st.rpc.busy() || st.rebuildsInFlight || pm()->acceptPending() ||
            (pm()->previewPending() && pm()->previewError().empty())) return;
        if (!uxCheck("atomic_cancel_first_preview_rejected",
                     pm()->active() && !pm()->previewError().empty() &&
                     st.docMirror.docId() == s.part,
                     {{"error", pm()->previewError()}, {"tree", st.docMirror.tree()},
                      {"status", st.docMirror.featureStatus()}})) return;
        if (!uxCheck("failed_preview_cannot_label_or_commit",
                     pm()->failedPreviewUnchanged() && pm()->calloutItems(st).empty(),
                     {{"error", pm()->previewError()}})) return;
        shoot("atomic_cancel_rejected"); uxNext(3204); return;
    case 3204:
        if (uxTypeDim("box", "length", "12mm", false)) uxNext(3205, 0);
        return;
    case 3205:
        if (s.input.key(ImGuiKey_Enter)) uxNext(3206, 0);
        return;
    case 3206:
        if (!idle()) return;
        s.feature = pm()->targetId();
        if (!uxCheck("atomic_cancel_corrected_preview",
                     pm()->active() && pm()->previewError().empty() && !s.feature.empty() &&
                     std::abs(value("length") - 12.0) < 1e-6 && uxSolid(uxMass(st)),
                     {{"feature", current()}, {"error", pm()->previewError()},
                      {"status", st.docMirror.featureStatus()}})) return;
        uxNext(3207); return;
    case 3207:
        if (clickCancel()) uxNext(3208, 0);
        return;
    case 3208: {
        if (!idle()) return;
        const auto& tree = st.docMirror.tree();
        const bool noFeatures = tree.is_object() && (!tree.contains("features") ||
            (tree["features"].is_array() && tree["features"].empty()));
        if (!uxCheck("atomic_cancel_restores_empty_new_part",
                     !pm()->active() && st.docMirror.docId() == s.part && noFeatures,
                     {{"tree", tree}, {"status", st.docMirror.featureStatus()}})) return;
        uxNext(3210, 0); return;
    }
    case 3210:
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        if (!uxNewBox(st, "Pending result edit")) return;
        s.part = st.docMirror.docId();
        s.feature = s.box;
        if (!uxCheck("pending_result_editor_open", pm()->openForEdit(st, s.feature),
                     {{"feature", current()}})) return;
        uxNext(3211); return;
    case 3211:
        if (!idle()) return;
        if (pipingNow() - s.stepStart < 0.6) return;   // the line waits for the form to settle
        if (!uxEnsurePmStatus("pending_result_initial_status", "Preview up to date")) return;
        s.background = {{"base_revision", st.docMirror.revision()}, {"barrier", nullptr}};
        uxNext(3212, 0); return;
    case 3212:
        if (uxTypeDim("box", "length", "48mm", true)) {
            // This real read is deliberately queued ahead of the actual edit. The debounce
            // holds the worker FIFO without inventing a response or touching PM state.
            st.rpc.callCoalesced("doc_tree", {{"doc_id", s.part}},
                [&s](const core::RpcResult& result) {
                    s.background["barrier"] = {{"ok", result.ok}, {"result", result.result},
                                                {"error", result.err}};
                }, "uxquality-pending-result-barrier", 15000, 12000);
            uxNext(3213, 0);
        }
        return;
    case 3213:
        if (clickOk()) uxNext(3214, 0);
        return;
    case 3214:
        if (!uxCheck("pending_result_real_apply_queued",
                     pm()->active() && pm()->acceptPending() && st.rebuildsInFlight > 0 &&
                     st.rpc.interactionBusy() && s.background["barrier"].is_null() &&
                     st.docMirror.revision() == s.background["base_revision"],
                     {{"accept_pending", pm()->acceptPending()}, {"rebuilds_queued", st.rebuildsInFlight},
                      {"interaction_busy", st.rpc.interactionBusy()}, {"fixture", s.background}})) return;
        if (!uxEnsurePmStatus("pending_result_applying_rendered",
                              "Applying final result\xe2\x80\xa6")) return;
        uxNext(3215, 0); return;
    case 3215:
        if (!uxCheck("pending_result_barrier_still_held",
                     s.background["barrier"].is_null() && st.rebuildsInFlight > 0,
                     {{"fixture", s.background}, {"rebuilds_queued", st.rebuildsInFlight}})) return;
        uxNext(3216, 0); return;
    case 3216:
        if (uxTypeDim("box", "length", "not-a-dimension", true)) uxNext(3217, 0);
        return;
    case 3217:
        if (s.input.key(ImGuiKey_Enter)) uxNext(32171, 0);
        return;
    case 32171:
        if (uxFieldClick("box", "length", "##dim")) uxNext(3218, 0);
        return;
    case 3218:
        if (!uxCheck("pending_result_new_invalid_edit_precedes_callback",
                     pm()->active() && pm()->acceptPending() && uxInlineError() &&
                     s.background["barrier"].is_null() && st.rebuildsInFlight > 0 &&
                     st.docMirror.revision() == s.background["base_revision"],
                     {{"fixture", s.background}, {"items", ui::audit::observedItems()},
                      {"rebuilds_queued", st.rebuildsInFlight}})) return;
        if (!uxTypedDimension("box", "length", "not-a-dimension", false)) return;
        uxNext(3219, 0); return;
    case 3219: {
        if (st.rpc.busy() || st.rebuildsInFlight) return;
        const auto* field = uxField("box", "length", "##dim");
        const ImGuiID id = field ? field->value("id", ImGuiID(0)) : 0;
        const auto* input = id ? ImGui::GetInputTextState(id) : nullptr;
        const std::string buffer = input && input->TextA.Data ? input->TextA.Data : "";
        const auto mass = uxMass(st);
        if (!uxCheck("pending_result_preserves_new_invalid_edit",
                     s.background["barrier"].is_object() &&
                     s.background["barrier"].value("ok", false) &&
                     st.docMirror.revision() == s.background["base_revision"].get<int>() + 1 &&
                     std::abs(value("length") - 48.0) < 1e-6 && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) - 28800.0) < 0.01 &&
                     pm()->active() && pm()->acceptPending() && pm()->previewError().empty() &&
                     uxInlineError() && id && ImGui::GetCurrentContext()->ActiveId == id &&
                     buffer == "not-a-dimension",
                     {{"fixture", s.background}, {"feature", current()}, {"mass", mass},
                      {"input", buffer}, {"active_id", ImGui::GetCurrentContext()->ActiveId},
                      {"field", field ? *field : nlohmann::json()},
                      {"items", ui::audit::observedItems()}})) return;
        uxNext(3223, 0); return;
    }
    case 3223:
        if (!uxEnsurePmStatus("pending_result_editing_rendered",
                              "Editing\xe2\x80\xa6 (live preview)")) return;
        uxNext(3220, 0); return;
    case 3220:
        if (uxTypeDim("box", "length", "52mm", false)) uxNext(3221, 0);
        return;
    case 3221:
        if (clickOk()) uxNext(3222, 0);
        return;
    case 3222: {
        if (!idle()) return;
        const auto mass = uxMass(st);
        if (!uxCheck("pending_result_corrected_edit_committed",
                     !pm()->active() && std::abs(value("length") - 52.0) < 1e-6 &&
                     uxSolid(mass) && std::abs(mass.value("volume_mm3", 0.0) - 31200.0) < 0.01,
                     {{"feature", current()}, {"mass", mass}})) return;
        uxRegressionDone("cancel_atomic", 3300); return;
    }
    case 3300:
        if (!uxExtrudeFixture(st, false)) return;
        s.baseline = current(); uxNext(3301); return;
    case 3301:
        if (uxTypeDim("extrude", "depth", "12mm", true)) uxNext(3302, 0);
        return;
    case 3302:
        if (clickOk()) uxNext(3303, 0);
        return;
    case 3303: {
        if (!idle()) return;
        const auto f = current();
        const auto p = f.value("params", nlohmann::json::object());
        if (!uxCheck("inward_draft_survives_depth_edit",
                     !pm()->active() && p.contains("depth") &&
                     std::abs(uxNumber(p["depth"]) - 12.0) < 1e-6 &&
                     p.contains("draft") && std::abs(uxNumber(p["draft"]) - 5.0) < 1e-6 &&
                     p.contains("draft_outward") && !p.value("draft_outward", true) &&
                     uxSolid(uxMass(st)),
                     {{"before", s.baseline}, {"after", f}, {"status", st.docMirror.featureStatus()}}))
            return;
        uxRegressionDone("inward_draft", 3400); return;
    }

    case 3400: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Legacy variable fixture")) return;
        const auto equation = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "UXEndRadius"}, {"expr", "3"}}
        }));
        const auto blend = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Legacy variable"},
                {"params", {{"radius", 2.0}, {"radius2", {{"value", 2.0}, {"expr", "UXEndRadius"}}}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}}
        }));
        s.feature = blend.id_map.is_object() ? blend.id_map.value("$0", std::string()) : "";
        const bool loaded = blend.ok && !blend.aicm_path.empty() &&
                            st.loadDocMesh(blend.aicm_path, error);
        const auto fixtureStatus = uxStatus(blend.feature_status, s.feature);
        const auto requested = fixtureStatus.is_object()
            ? fixtureStatus.value("data", nlohmann::json::object())
                  .value("fillet", nlohmann::json::object()).value("requested", nlohmann::json::object())
            : nlohmann::json::object();
        const auto fixtureParams = current().value("params", nlohmann::json::object());
        if (!uxCheck("legacy_variable_fixture", equation.ok && loaded && !s.feature.empty() &&
                     !fixtureParams.contains("type") && fixtureParams.contains("radius2") &&
                     uxNumber(fixtureParams["radius2"]) == 2.0 &&
                     std::abs(uxNumber(requested.value("radius2", nlohmann::json())) - 3.0) < 1e-6 &&
                     pm()->openForEdit(st, s.feature),
                     {{"status", blend.feature_status}, {"tree", blend.tree},
                      {"error", blend.error_message}, {"mesh_error", error}})) return;
        uxNext(3401); return;
    }
    case 3401: {
        const auto* endpoint = uxField("fillet", "radius2", "##dim");
        if (!uxCheck("legacy_variable_endpoint_rendered",
                     endpoint && endpoint->value("visible", false),
                     {{"feature", current()}, {"item", endpoint ? *endpoint : nlohmann::json()}}))
            return;
        shoot("legacy_variable_endpoint"); uxNext(3402); return;
    }
    case 3402:
        if (uxTypeDim("fillet", "radius", "2.5mm", true)) uxNext(3403, 0);
        return;
    case 3403:
        if (clickOk()) uxNext(3404, 0);
        return;
    case 3404: {
        if (!idle()) return;
        const auto f = current();
        const auto p = f.value("params", nlohmann::json::object());
        const auto endpoint = p.value("radius2", nlohmann::json());
        const auto status = uxStatus(st.docMirror.featureStatus(), s.feature);
        if (!uxCheck("legacy_variable_expression_endpoint_preserved",
                     !pm()->active() && !p.contains("type") &&
                     std::abs(uxNumber(p.value("radius", nlohmann::json())) - 2.5) < 1e-6 &&
                     endpoint.is_object() && endpoint.value("expr", std::string()) == "UXEndRadius" &&
                     status.is_object() && status.value("ok", false) &&
                     std::abs(uxNumber(status.value("data", nlohmann::json::object())
                         .value("fillet", nlohmann::json::object())
                         .value("requested", nlohmann::json::object())
                         .value("radius2", nlohmann::json())) - 3.0) < 1e-6 && uxSolid(uxMass(st)),
                     {{"feature", f}, {"status", status}})) return;
        uxRegressionDone("legacy_variable", 3410); return;
    }

    case 3410: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Legacy equal expression fixture")) return;
        const auto equation = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "UXEqualRadius"}, {"expr", "2"}}
        }));
        const auto blend = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Legacy equal"},
                {"params", {{"radius", 2.0}, {"radius2", {{"value", 7.0}, {"expr", "UXEqualRadius"}}}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}}
        }));
        s.feature = blend.id_map.is_object() ? blend.id_map.value("$0", std::string()) : "";
        const auto status = uxStatus(blend.feature_status, s.feature);
        const auto requested = status.is_object()
            ? status.value("data", nlohmann::json::object())
                  .value("fillet", nlohmann::json::object()).value("requested", nlohmann::json::object())
            : nlohmann::json::object();
        const auto p = current().value("params", nlohmann::json::object());
        const bool loaded = blend.ok && !blend.aicm_path.empty() &&
                            st.loadDocMesh(blend.aicm_path, error);
        if (!uxCheck("legacy_equal_expression_fixture", equation.ok && loaded &&
                     !s.feature.empty() && !p.contains("type") && p.contains("radius2") &&
                     uxNumber(p["radius2"]) == 7.0 && requested.contains("radius2") &&
                     requested["radius2"].is_null() && pm()->openForEdit(st, s.feature),
                     {{"feature", current()}, {"status", status}, {"error", blend.error_message}}))
            return;
        uxNext(3411); return;
    }
    case 3411:
        if (uxTypeDim("fillet", "radius", "2.5mm", true)) uxNext(3412, 0);
        return;
    case 3412:
        if (clickOk()) uxNext(3413, 0);
        return;
    case 3413: {
        if (!idle()) return;
        const auto f = current();
        const auto p = f.value("params", nlohmann::json::object());
        const auto endpoint = p.value("radius2", nlohmann::json());
        const auto status = uxStatus(st.docMirror.featureStatus(), s.feature);
        const auto requested = status.is_object()
            ? status.value("data", nlohmann::json::object())
                  .value("fillet", nlohmann::json::object()).value("requested", nlohmann::json::object())
            : nlohmann::json::object();
        if (!uxCheck("legacy_equal_expression_keeps_binding",
                     !pm()->active() && !p.contains("type") && endpoint.is_object() &&
                     endpoint.value("expr", std::string()) == "UXEqualRadius" &&
                     std::abs(uxNumber(p.value("radius", nlohmann::json())) - 2.5) < 1e-6 &&
                     status.is_object() && status.value("ok", false) &&
                     std::abs(uxNumber(requested.value("radius2", nlohmann::json())) - 2.0) < 1e-6 &&
                     uxSolid(uxMass(st)),
                     {{"feature", f}, {"status", status}})) return;
        uxRegressionDone("legacy_equal_expression", 3500); return;
    }

    case 3500: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Expression reopen fixture")) return;
        const auto equation = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "UXRadius"}, {"expr", "100"}}
        }));
        const auto blend = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "Expression fillet"},
                {"params", {{"type", "constant"}, {"radius", {{"value", 100.0}, {"expr", "UXRadius"}}}}},
                {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}}
        }));
        s.feature = blend.id_map.is_object() ? blend.id_map.value("$0", std::string()) : "";
        const auto status = uxStatus(blend.feature_status, s.feature);
        const auto data = status.is_object() && status.contains("data") && status["data"].is_object()
            ? status["data"].value("fillet", nlohmann::json()) : nlohmann::json();
        const double effective = data.is_object() && data.contains("effective") &&
                                 data["effective"].is_object()
            ? data["effective"].value("radius", -1.0) : -1.0;
        if (!uxCheck("reopen_expression_corrected_fixture", equation.ok && blend.ok &&
                     !s.feature.empty() && effective > 0.0 && effective < 100.0 &&
                     data.value("covered_edges", 0) == 4,
                     {{"status", status}, {"tree", blend.tree}, {"error", blend.error_message}}))
            return;
        s.baseline = {{"effective", effective}};
        const std::string path = (std::filesystem::absolute(s.dir) / "reopen_expression.step+").string();
        s.baseline["path"] = path;
        const bool saved = st.docMirror.save(st.worker, path, error);
        const bool opened = saved && st.docMirror.open(st.worker, path, error);
        if (!uxCheck("reopen_expression_saved", opened && uxFeature(st, s.feature),
                     {{"path", path}, {"error", error}, {"tree", st.docMirror.tree()}})) return;
        st.addDocTab(false);
        if (!st.docMirror.lastOpenedAicm().empty() &&
            !uxCheck("reopen_expression_mesh", st.loadDocMesh(st.docMirror.lastOpenedAicm(), error),
                     {{"error", error}})) return;
        s.baseline["reopened_revision"] = st.docMirror.revision();
        if (!uxCheck("reopen_expression_editor", pm()->openForEdit(st, s.feature),
                     {{"feature", current()}})) return;
        uxNext(3501); return;
    }
    case 3501: {
        const auto f = current();
        const auto p = f.value("params", nlohmann::json::object());
        const auto radius = p.value("radius", nlohmann::json());
        const auto* item = uxField("fillet", "radius", "##dim");
        if (!uxCheck("reopened_expression_stays_bound",
                     radius.is_object() && radius.value("expr", std::string()) == "UXRadius" &&
                     uxNumber(radius) == 100.0 && item && item->value("visible", false),
                     {{"feature", f}, {"item", item ? *item : nlohmann::json()}})) return;
        shoot("reopened_expression"); uxNext(3502); return;
    }
    case 35011:
        if (uxFieldClick("fillet", "type", "##combo")) uxNext(35012);
        return;
    case 35012:
        if (uxClick("Constant Size", "##Combo")) uxNext(35013, 0);
        return;
    case 35013: {
        if (!idle()) return;
        const auto f = current();
        const auto radius = f.value("params", nlohmann::json::object()).value("radius", nlohmann::json());
        if (!uxCheck("reopened_expression_survives_unrelated_form_edit",
                     pm()->active() && st.docMirror.revision() > s.baseline.value("reopened_revision", -1) &&
                     radius.is_object() && radius.value("expr", std::string()) == "UXRadius" &&
                     uxNumber(radius) == 100.0,
                     {{"feature", f}, {"revision", st.docMirror.revision()},
                      {"status", st.docMirror.featureStatus()}})) return;
        uxNext(35014); return;
    }
    case 3502: {
        // Mouse release has been rendered, but no later preview has been admitted.
        // Inspect the editor on that very next tick, before finishing the gesture.
        if (s.input.phase == 3) {
            std::string displayed;
            for (const auto& item : pm()->calloutItems(st))
                if (item.label == "Radius") displayed = item.value;
            const double effective = s.baseline.value("effective", -1.0);
            const double shown = std::strtod(displayed.c_str(), nullptr);
            const auto authored = current().value("params", nlohmann::json::object())
                                         .value("radius", nlohmann::json());
            if (!uxCheck("reopened_expression_unbind_keeps_effective_radius",
                         pm()->active() && st.docMirror.revision() ==
                             s.baseline.value("reopened_revision", -1) &&
                         authored.is_object() && authored.value("expr", std::string()) == "UXRadius" &&
                         !displayed.empty() && displayed[0] != '=' &&
                         std::abs(shown - effective) < 0.02,
                         {{"displayed", displayed}, {"effective", effective}, {"feature", current()},
                          {"revision", st.docMirror.revision()}, {"status", st.docMirror.featureStatus()}}))
                return;
            s.baseline["unbound_before_preview"] = true;
            shoot("reopened_expression_unbound");
        }
        if (uxFieldClick("fillet", "radius", "=##dim_txt")) {
            if (!uxCheck("reopened_unbind_observed_before_preview",
                         s.baseline.value("unbound_before_preview", false), {})) return;
            uxNext(3504, 0);
        }
        return;
    }
    case 3504:
        if (clickOk()) uxNext(3505, 0);
        return;
    case 3505:
        if (!idle()) return;
        if (!uxCheck("unbound_expression_commits_effective_radius",
                     !pm()->active() && std::abs(value("radius") - s.baseline.value("effective", -1.0)) < 0.02 &&
                     uxSolid(uxMass(st)), {{"feature", current()}, {"status", st.docMirror.featureStatus()}}))
            return;
        if (!uxCheck("reopen_expression_again",
                     st.docMirror.open(st.worker, s.baseline.value("path", std::string()), error),
                     {{"error", error}})) return;
        st.addDocTab(false);
        if (!st.docMirror.lastOpenedAicm().empty() &&
            !uxCheck("reopen_expression_again_mesh", st.loadDocMesh(st.docMirror.lastOpenedAicm(), error),
                     {{"error", error}})) return;
        s.baseline["reopened_revision"] = st.docMirror.revision();
        if (!uxCheck("reopen_expression_again_editor", pm()->openForEdit(st, s.feature),
                     {{"feature", current()}})) return;
        uxNext(35011); return;
    case 35014:
        if (clickCancel()) uxNext(35015, 0);
        return;
    case 35015:
        if (!idle()) return;
        uxRegressionDone("fillet_reopen", 3600); return;

    case 3600: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("thread_autosize_new_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        const auto shaft = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "M12 shaft"},
                {"params", {{"radius", 6.0}, {"height", 10.0}, {"centered", true}}}}}}
        }));
        nlohmann::json face;
        for (int i = 1; i <= 12; ++i) {
            const auto candidate = nlohmann::json::parse(
                st.docMirror.resolvePick(st.worker, 1, "face", i, error), nullptr, false);
            if (candidate.is_object() && candidate.value("surf", "") == "cylinder" &&
                candidate.contains("radius") && candidate["radius"].is_number() &&
                std::abs(candidate["radius"].get<double>() - 6.0) < 1e-6) {
                face = candidate; break;
            }
        }
        if (!uxCheck("thread_autosize_real_cylindrical_face", shaft.ok && face.is_object(),
                     {{"selector", face}, {"status", shaft.feature_status}, {"error", error}}))
            return;
        s.baseline = face;
        const auto thread = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "thread"}, {"name", "M14 legacy size"},
                {"params", {{"size", "M14"}, {"mode", "cosmetic"}, {"style", "external"}}},
                {"refs", {{"target_face", face}}}}}}
        }));
        s.feature = thread.id_map.is_object() ? thread.id_map.value("$0", std::string()) : "";
        const bool loaded = thread.ok && !thread.aicm_path.empty() &&
                            st.loadDocMesh(thread.aicm_path, error);
        if (!uxCheck("thread_autosize_unsupported_fixture", loaded && !s.feature.empty() &&
                     pm()->openForEdit(st, s.feature),
                     {{"feature", current()}, {"status", thread.feature_status},
                      {"error", thread.error_message}, {"mesh_error", error}})) return;
        uxNext(3601); return;
    }
    case 3601: {
        const auto* combo = uxField("thread", "size", "##combo");
        if (!uxCheck("thread_autosize_unsupported_control",
                     combo && combo->value("visible", false) &&
                     current().value("params", nlohmann::json::object()).value("size", "") == "M14",
                     {{"feature", current()}, {"item", combo ? *combo : nlohmann::json()}})) return;
        shoot("thread_autosize_unsupported"); uxNext(3602); return;
    }
    case 3602:
        if (uxClick("##well", "FeatureManager")) uxNext(3603, 0);
        return;
    case 3603: {
        // Re-pick the actual M12 shaft face: the first delivery removes the existing
        // identical reference, the second uses the ordinary viewport selection route.
        const bool removed = pm()->routePick(s.baseline, static_cast<int>(render::PickKind::Face), 1, 0);
        const bool picked = pm()->routePick(s.baseline, static_cast<int>(render::PickKind::Face), 1, 0);
        if (!uxCheck("thread_autosize_real_face_pick", removed && picked,
                     {{"selector", s.baseline}, {"removed", removed}, {"picked", picked}})) return;
        uxNext(3604, 0); return;
    }
    case 3604:
        if (clickOk()) uxNext(3605, 4);
        return;
    case 3605: {
        if (st.rpc.busy() || st.rebuildsInFlight || pm()->acceptPending() ||
            (pm()->previewPending() && pm()->previewError().empty())) return;
        const auto f = current();
        const auto p = f.value("params", nlohmann::json::object());
        if (!uxCheck("thread_autosize_clears_unsupported_size",
                     !pm()->active() && p.value("size", std::string()) == "M12",
                     {{"feature", f}, {"error", pm()->previewError()},
                      {"status", st.docMirror.featureStatus()}, {"selector", s.baseline}})) return;
        uxRegressionDone("thread_autosize", 3700); return;
    }

    case 3700:
        if (!uxExtrudeFixture(st, true)) return;
        uxNext(3701); return;
    case 3701:
        if (uxFieldClick("surf_extrude", "end", "##combo")) uxNext(3702);
        return;
    case 3702:
        if (uxClick("Through All", "##Combo")) uxNext(3703);
        return;
    case 3703:
        if (clickOk()) uxNext(3704, 0);
        return;
    case 3704: {
        if (st.rpc.busy() || st.rebuildsInFlight || pm()->acceptPending() ||
            (pm()->previewPending() && pm()->previewError().empty())) return;
        const auto f = current();
        const auto p = f.value("params", nlohmann::json::object());
        const auto status = uxStatus(st.docMirror.featureStatus(), s.feature);
        if (!uxCheck("surface_through_all_commits",
                     !pm()->active() && p.value("end", std::string()) == "through_all" &&
                     status.is_object() && status.value("ok", false) && st.hasDocMesh,
                     {{"feature", f}, {"status", status}, {"preview_error", pm()->previewError()}}))
            return;
        uxRegressionDone("surface_through_all", 3750); return;
    }
    case 3750: {
        // Offset the trim tool so picking the wrong side changes the downstream solid's mass.
        using json = nlohmann::json;
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxCheck("surface_sides_part", st.docMirror.newPart(st.worker, error),
                     {{"error", error}})) return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        auto rectangle = [](const char* plane, double z, double w, double h) {
            const json pts = {{-w, -h}, {w, -h}, {w, h}, {-w, h}};
            json edges = json::array();
            for (int i = 0; i < 4; ++i)
                edges.push_back({{"id", "e" + std::to_string(i + 1)}, {"type", "line"},
                                 {"p1", pts[i]}, {"p2", pts[(i + 1) % 4]}});
            return json{{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Profile"},
                {"params", {{"entities", edges}, {"constraints", json::array()}, {"offset", z}}},
                {"refs", {{"plane", plane}}}}}};
        };
        const auto plate = st.docMirror.applyOps(st.worker, json::array({
            rectangle("plane.top", 0, 20, 15),
            {{"op", "add_feature"}, {"feature", {{"type", "surf_planar"}, {"name", "Sheet"},
                {"params", json::object()}, {"refs", {{"profile", json::array({
                    {{"kind", "region"}, {"sketch", "$0"}, {"centroid", {0, 0}}}})}}}}}},
            rectangle("plane.front", 5, 40, 40),
            {{"op", "add_feature"}, {"feature", {{"type", "surf_trim"}, {"name", "Trim"},
                {"params", {{"keep", "outside"}}},
                {"refs", {{"surface", {{"kind", "body"}, {"owner_feature", "$1"}}},
                          {"tool", {{"kind", "region"}, {"sketch", "$2"}}}}}}}},
            {{"op", "add_feature"}, {"feature", {{"type", "surf_thicken"}, {"name", "Thicken"},
                {"params", {{"thickness", 2.0}}},
                {"refs", {{"surface", {{"kind", "body"}, {"owner_feature", "$3"}}}}}}}}
        }));
        s.feature = plate.id_map.is_object() ? plate.id_map.value("$3", "") : "";
        s.secondary = plate.id_map.is_object() ? plate.id_map.value("$4", "") : "";
        const auto mass = uxMass(st);
        if (!uxCheck("surface_legacy_trim", plate.ok && st.loadDocMesh(plate.aicm_path, error) &&
                     uxSolid(mass) && std::abs(mass.value("volume_mm3", 0.0) - 1600) < 1e-4 &&
                     pm()->openForEdit(st, s.feature),
                     {{"status", plate.feature_status}, {"mass", mass}, {"error", error}})) return;
        uxNext(3751, 6); return;
    }
    case 3751:
        if (uxFieldClick("surf_trim", "keep", "##combo")) uxNext(3752);
        return;
    case 3752:
        shoot("surface_trim_choices"); uxNext(3753); return;
    case 3753:
        if (uxClick("Positive side", "##Combo")) uxNext(3754, 0);
        return;
    case 3754:
    case 3757:
    case 3760:
        if (clickOk()) uxNext(s.step + 1, 4);
        return;
    case 3755:
    case 3758:
    case 3761: {
        if (st.rpc.documentLaneBusy() || st.rebuildsInFlight ||
            pm()->previewPending() || pm()->acceptPending()) return;
        const auto mass = uxMass(st);
        const auto feature = current();
        const bool trim = s.step == 3755, reverse = s.step == 3758;
        const auto params = feature.value("params", nlohmann::json::object());
        const bool saved = trim ? params.value("keep", "") == "positive" :
            reverse ? params.value("flip", false) : params.value("side", "") == "both";
        const double z = trim ? 1.0 : reverse ? -1.0 : 0.0;
        if (!uxCheck(trim ? "trim_positive" : reverse ? "thicken_reversed" : "thicken_symmetric",
                     saved && !pm()->active() && uxSolid(mass) &&
                     std::abs(mass.value("volume_mm3", 0.0) - 800) < 1e-4 &&
                     mass.contains("com") && mass["com"].size() == 3 &&
                     std::abs(uxNumber(mass["com"][2]) - z) < 1e-5,
                     {{"mass", mass}, {"feature", feature}, {"error", pm()->previewError()}})) return;
        if (s.step == 3761) { uxRegressionDone("surface_sides", 3800); return; }
        s.feature = s.secondary;
        if (!uxCheck(reverse ? "reopen_thicken" : "edit_thicken",
                     pm()->openForEdit(st, s.feature), {{"feature", s.feature}})) return;
        uxNext(s.step + 1, 6); return;
    }
    case 3756:
        if (uxFieldClick("surf_thicken", "flip", "##chk")) uxNext(3757, 0);
        return;
    case 3759:
        shoot("surface_reverse"); uxNext(37591); return;
    case 37591:
        if (uxFieldClick("surf_thicken", "side", "##combo")) uxNext(37592);
        return;
    case 37592:
        if (uxClick("Symmetric", "##Combo")) uxNext(3760, 0);
        return;
    default:
        sketchAndStudies();
    }
}

}  // namespace scenario_detail
