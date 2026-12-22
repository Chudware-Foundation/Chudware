#include "scenarios_ux_internal.h"
#include "../core/app_state.h"
#include "../app_commands.h"
#include "property_manager.h"
#include "ecad/ecad_panel.h"
#include "ecad/ecad_mirror.h"
#include "sim_manager.h"
#include "sketch_mode.h"
#include "sketch3d_mode.h"
#include "ui_audit.h"
#include "widgets/ribbon.h"
#include "viewport_panel.h"
#include "layout.h"
#include "../ui_theme.h"
#include "firmware/fw_workspace.h"

#include "gl_compat.h"
#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>

namespace scenario_detail {

// Resize so the client area is exactly w x h. The Windows title bar absorbs the OS frame into the
// client area, which GLFW still adds on top of the size it is asked for.
static void uxSetWindowSize(GLFWwindow* win, int w, int h) {
    glfwSetWindowSize(win, w, h);
#ifdef _WIN32
    int cw = 0, ch = 0;
    glfwGetWindowSize(win, &cw, &ch);
    if (cw != w || ch != h) glfwSetWindowSize(win, 2 * w - cw, 2 * h - ch);
#endif
}

static int uxReasonToastCount(AppState& st, const std::string& reason) {
    std::lock_guard<std::mutex> lock(st.toastsMtx);
    int count = 0;
    for (const auto& toast : st.toasts)
        if (toast.msg == reason) count += toast.count;
    return count;
}

void UxQualityFrame::modeling() {
    auto& st = app;
    auto& s = shot;
    std::string error;
    switch (s.step) {
    case 0:
        if (!uxCheck("item_observer_ready", !ui::audit::observedItems().empty() &&
                     !ui::audit::observedWindows().empty(),
                     {{"item_count", ui::audit::observedItems().size()},
                      {"window_count", ui::audit::observedWindows().size()}})) return;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "UX fillet blank")) return;
        uxNext(1); return;
    case 1: {
        // Every case starts from the same blank; the engine resolves all four vertical edges.
        struct Case { const char* name; const char* type; double radius; double radius2;
                      bool expression = false; };
        static const Case cases[] = {
            {"constant_large", "constant", 100.0, 0.0},
            {"constant_tiny", "constant", 1e-12, 0.0},
            {"constant_zero", "constant", 0.0, 0.0},
            {"constant_negative", "constant", -1.0, 0.0},
            {"variable_large", "variable", 100.0, 3.0},
            {"variable_tiny", "variable", 1e-12, 3.0},
            {"variable_zero", "variable", 0.0, 3.0},
            {"variable_negative", "variable", -1.0, 3.0},
            {"constant_expression", "constant", 100.0, 0.0, true},
            {"variable_expression", "variable", 100.0, 3.0, true},
        };
        const Case& c = cases[s.filletCase];
        nlohmann::json params = {{"type", c.type}, {"radius", c.radius}};
        if (std::strcmp(c.type, "variable") == 0) params["radius2"] = c.radius2;
        if (c.expression) {
            const auto eq = st.docMirror.applyOps(st.worker, nlohmann::json::array({
                {{"op", "eq_set"}, {"name", "UXRadius"}, {"expr", "100"}}
            }));
            if (!uxCheck("fillet_expression_fixture", eq.ok, {{"error", eq.error_message}})) return;
            params["radius"] = {{"value", c.radius}, {"expr", "UXRadius"}};
        }
        const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", c.name},
                {"params", params}, {"refs", {{"edges", {{"of", "edge"}, {"parallel", "z"}}}}}}}}
        }));
        s.feature = result.id_map.is_object() ? result.id_map.value("$0", std::string()) : "";
        const auto status = uxStatus(result.feature_status, s.feature);
        const auto data = status.is_object() && status.contains("data") && status["data"].is_object()
                              ? status["data"].value("fillet", nlohmann::json()) : nlohmann::json();
        const auto* feature = uxFeature(st, s.feature);
        bool evidence = result.ok && feature && data.is_object() &&
                        data.contains("requested") && data.contains("effective") &&
                        data["effective"].is_object() && data["effective"].contains("radius") &&
                        data["effective"]["radius"].is_number() &&
                        data.value("selected_edges", 0) == 4 &&
                        data.value("covered_edges", 0) == 4 &&
                        data.value("adjustment", std::string("none")) != "none";
        const double effective = evidence ? data["effective"]["radius"].get<double>() : -1.0;
        evidence = evidence && std::isfinite(effective) && effective > 0.0 &&
                   (c.radius > 10.0 ? effective < c.radius : effective > c.radius);
        if (evidence)
            evidence = data["requested"].is_object() &&
                       data["requested"].contains("radius") &&
                       data["requested"]["radius"].is_number() &&
                       data["requested"]["radius"].get<double>() == c.radius;
        if (evidence && std::strcmp(c.type, "variable") == 0) {
            evidence = data["effective"].contains("radius2") &&
                       data["effective"]["radius2"].is_number() &&
                       data["effective"]["radius2"].get<double>() > 0.0 &&
                       data["requested"].contains("radius2") &&
                       data["requested"]["radius2"].is_number() &&
                       data["requested"]["radius2"].get<double>() == c.radius2 &&
                       std::abs(uxNumber((*feature)["params"]["radius2"]) -
                                data["effective"]["radius2"].get<double>()) < 1e-6;
        }
        if (evidence && c.expression) {
            const auto& p = (*feature)["params"]["radius"];
            const auto derived = feature->value("data", nlohmann::json::object())
                                     .value("fillet_effective", nlohmann::json());
            evidence = p.is_object() && p.value("expr", std::string()) == "UXRadius" &&
                       derived.is_object() && derived.contains("effective") &&
                       std::abs(derived["effective"].value("radius", -1.0) - effective) < 1e-6;
        } else if (evidence) {
            evidence = std::abs(uxNumber((*feature)["params"]["radius"]) - effective) <=
                       std::max(1e-8, std::abs(effective) * 1e-6);
        }
        const bool loaded = result.ok && !result.aicm_path.empty() &&
                            st.loadDocMesh(result.aicm_path, error);
        const auto mass = uxMass(st);
        const double volume = mass.value("volume_mm3", 0.0);
        const double expectedVolume = 24000.0 - (4.0 - std::acos(-1.0)) * effective * effective * 20.0;
        const bool geometryMatches = std::strcmp(c.type, "constant") != 0 ||
                                     std::abs(volume - expectedVolume) < 0.1;
        if (!uxCheck(std::string("fillet_") + c.name, evidence && loaded && uxSolid(mass) &&
                     geometryMatches,
                     {{"request", params}, {"feature", feature ? *feature : nlohmann::json()},
                      {"status", status}, {"mass", mass}, {"expected_constant_volume", expectedVolume},
                      {"mesh_error", error},
                      {"error", result.error_message}})) return;
        shoot(std::string("fillet_") + c.name);
        uxNext(2); return;
    }
    case 2:
        if (!uxCheck("matrix_fillet_editor", pm()->openForEdit(st, s.feature),
                     {{"feature", current()}, {"case_index", s.filletCase}})) return;
        uxNext(300); return;
    case 300: {
        static const char* inputs[] = {"100mm", "0.000000000001mm", "0mm", "-1mm",
                                       "100mm", "0.000000000001mm", "0mm", "-1mm",
                                       "=UXRadius", "=UXRadius"};
        if (uxTypeDim("fillet", "radius", inputs[s.filletCase], s.filletCase < 8)) {
            shoot("fillet_input_" + std::to_string(s.filletCase));
            uxNext(301, 0);
        }
        return;
    }
    case 301:
        if (clickOk()) uxNext(302, 0);
        return;
    case 302: {
        if (!idle()) return;
        static const double requests[] = {100.0, 1e-12, 0.0, -1.0, 100.0,
                                          1e-12, 0.0, -1.0, 100.0, 100.0};
        const auto status = uxStatus(st.docMirror.featureStatus(), s.feature);
        const auto data = status.is_object() && status.contains("data") && status["data"].is_object()
                              ? status["data"].value("fillet", nlohmann::json()) : nlohmann::json();
        const auto f = current();
        const auto radius = f.value("params", nlohmann::json::object()).value("radius", nlohmann::json());
        const auto mass = uxMass(st);
        bool valid = !pm()->active() && data.is_object() && data.contains("requested") &&
                     data["requested"].is_object() && data["requested"].contains("radius") &&
                     data["requested"]["radius"].is_number() &&
                     data["requested"]["radius"].get<double>() == requests[s.filletCase] &&
                     data.contains("effective") && data["effective"].is_object() &&
                     data["effective"].contains("radius") && data["effective"]["radius"].is_number() &&
                     data.value("selected_edges", 0) == 4 && data.value("covered_edges", 0) == 4;
        if (valid) {
            const double effective = data["effective"]["radius"].get<double>();
            valid = effective > 0.0 && std::isfinite(effective) &&
                (requests[s.filletCase] > 10.0 ? effective < requests[s.filletCase]
                                               : effective > requests[s.filletCase]);
            if (s.filletCase < 8)
                valid = valid && std::abs(uxNumber(radius) - effective) < 1e-6;
            else
                valid = valid && radius.is_object() &&
                        radius.value("expr", std::string()) == "UXRadius" &&
                        f.value("data", nlohmann::json::object()).contains("fillet_effective");
        }
        if (!uxCheck("fillet_ui_matrix_" + std::to_string(s.filletCase), valid && uxSolid(mass),
                     {{"feature", f}, {"status", status}, {"mass", mass},
                      {"pending_observed", s.sawAcceptPending}})) return;
        if (++s.filletCase < 10) {
            if (!uxNewBox(st, "UX fillet blank")) return;
            uxNext(1); return;
        }
        s.filletCase = 0; uxNext(3); return;
    }
    case 3: {
        if (!uxNewBox(st, "UI fillet blank")) return;
        const auto eq = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "eq_set"}, {"name", "UXRadius"}, {"expr", "100"}}
        }));
        nlohmann::json edges = nlohmann::json::array();
        for (int i = 1; i <= 12; ++i) {
            const auto raw = st.docMirror.resolvePick(st.worker, 1, "edge", i, error);
            const auto edge = nlohmann::json::parse(raw, nullptr, false);
            if (edge.is_object() && edge.contains("axis") && edge["axis"].is_array() &&
                edge["axis"].size() == 3 && edge["axis"][2].is_number() &&
                std::abs(edge["axis"][2].get<double>()) > 0.9) edges.push_back(edge);
        }
        nlohmann::json params = {{"type", s.filletCase ? "variable" : "constant"}, {"radius", 2.0}};
        if (s.filletCase) params["radius2"] = 3.0;
        const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "fillet"}, {"name", "UI fillet"},
                {"params", params}, {"refs", {{"edges", edges}}}}}}
        }));
        s.feature = result.id_map.is_object() ? result.id_map.value("$0", std::string()) : "";
        const bool loaded = result.ok && !result.aicm_path.empty() &&
                            st.loadDocMesh(result.aicm_path, error);
        if (!uxCheck("ui_fillet_fixture", eq.ok && edges.size() == 4 && loaded &&
                     !s.feature.empty() && pm()->openForEdit(st, s.feature),
                     {{"edges", edges}, {"status", result.feature_status},
                      {"error", result.error_message}})) return;
        uxNext(4); return;
    }
    case 4:
        if (uxTypeDim("fillet", "radius", "100mm", true)) uxNext(5, 0);
        return;
    case 5:
        if (s.input.key(ImGuiKey_Enter)) uxNext(6, 0);
        return;
    case 6: {
        if (!idle()) return;
        const auto status = uxStatus(st.docMirror.featureStatus(), s.feature);
        const auto data = status.is_object() && status.contains("data") && status["data"].is_object()
                              ? status["data"].value("fillet", nlohmann::json()) : nlohmann::json();
        std::string displayed;
        for (const auto& item : pm()->calloutItems(st))
            if (item.label == "Radius") displayed = item.value;
        const double effective = data.is_object() && data.contains("effective") &&
                                 data["effective"].is_object()
                                     ? data["effective"].value("radius", -1.0) : -1.0;
        const auto mass = uxMass(st);
        if (!uxCheck(s.filletCase ? "ui_variable_fillet_corrected" : "ui_constant_fillet_corrected",
                     pm()->active() && pm()->previewError().empty() && effective > 0.0 &&
                     effective < 100.0 && data.value("selected_edges", 0) == 4 &&
                     data.value("covered_edges", 0) == 4 &&
                     std::abs(value("radius") - effective) < 1e-6 &&
                     !displayed.empty() &&
                     std::abs(std::strtod(displayed.c_str(), nullptr) - effective) < 0.02 &&
                     !pm()->previewWarning().empty() && uxSolid(mass),
                     {{"feature", current()}, {"status", status}, {"displayed", displayed},
                      {"warning", pm()->previewWarning()}, {"mass", mass}})) return;
        shoot(s.filletCase ? "ui_variable_fillet" : "ui_constant_fillet");
        uxNext(7); return;
    }
    case 7:
        if (clickOk()) uxNext(8, 0);
        return;
    case 8:
        if (!idle()) return;
        if (!uxCheck("fillet_preview_accept", !pm()->active(), {{"feature", current()}})) return;
        if (!uxCheck("expression_fillet_editor", pm()->openForEdit(st, s.feature), {})) return;
        uxNext(9); return;
    case 9:
        if (uxTypeDim("fillet", "radius", "=UXRadius", true)) uxNext(40, 0);
        return;
    case 40:
        if (clickOk()) uxNext(41, 0);
        return;
    case 41: {
        if (!idle()) return;
        const auto f = current();
        const auto radius = f.value("params", nlohmann::json::object()).value("radius", nlohmann::json());
        const auto derived = f.value("data", nlohmann::json::object())
                                 .value("fillet_effective", nlohmann::json());
        const auto mass = uxMass(st);
        if (!uxCheck("ui_fillet_expression_preserved",
                     !pm()->active() && radius.is_object() &&
                     radius.value("expr", std::string()) == "UXRadius" && derived.is_object() &&
                     derived.contains("requested") && derived["requested"].value("radius", 0.0) == 100.0 &&
                     uxSolid(mass),
                     {{"feature", f}, {"status", st.docMirror.featureStatus()}, {"mass", mass}}))
            return;
        const std::string saved = (std::filesystem::absolute(s.dir) /
            (s.filletCase ? "variable_expression.step+" : "constant_expression.step+")).string();
        const bool savedOk = st.docMirror.save(st.worker, saved, error);
        const bool opened = savedOk && st.docMirror.open(st.worker, saved, error);
        if (!uxCheck("fillet_expression_warm_reopen",
                     opened && st.docMirror.lastOpenedCacheHit() && st.docMirror.lastOpenedWarm() &&
                     uxFeature(st, s.feature) &&
                     (*uxFeature(st, s.feature)).value("data", nlohmann::json::object())
                         .contains("fillet_effective"),
                     {{"path", saved}, {"error", error},
                      {"cache_hit", st.docMirror.lastOpenedCacheHit()},
                      {"warm", st.docMirror.lastOpenedWarm()}, {"tree", st.docMirror.tree()}})) return;
        st.addDocTab(false);
        if (++s.filletCase < 2) { uxNext(3); return; }
        if (!uxNewBox(st, "UX typed dimensions")) return;
        s.feature = s.box;
        s.part = st.docMirror.docId();
        s.partTab = st.activeTab;
        if (!uxCheck("box_editor_open", pm() && pm()->openForEdit(st, s.feature),
                     {{"feature", s.feature}})) return;
        s.baseline = current(); uxNext(10); return;
    }
    case 10:
        if (uxTypeDim("box", "length", "not-a-dimension", true)) uxNext(11, 0);
        return;
    case 11:
        if (clickOk()) uxNext(12, 4);
        return;
    case 12:
        if (!uxCheck("malformed_immediate_ok_stays_open",
                     pm()->active() && uxInlineError() && current() == s.baseline,
                     {{"feature", current()}, {"preview_error", pm()->previewError()},
                      {"items", ui::audit::observedItems()}})) return;
        shoot("box_invalid"); uxNext(13); return;
    case 13:
        if (uxTypeDim("box", "length", "48mm", false)) {
            s.sawAcceptPending = s.sawPreviewPending = false;
            uxNext(14, 0);
        }
        return;
    case 14:
        if (clickOk()) uxNext(15, 0);
        return;
    case 15:
        if (!idle()) return;
        if (!uxCheck("valid_immediate_ok_waits_for_real_result",
                     !pm()->active() && s.sawAcceptPending &&
                     std::abs(value("length") - 48.0) < 1e-6 && uxSolid(uxMass(st)),
                     {{"feature", current()}, {"accept_pending_observed", s.sawAcceptPending},
                      {"preview_pending_observed", s.sawPreviewPending},
                      {"status", st.docMirror.featureStatus()}})) return;
        st.settings.units = Units::IPS;
        if (!uxCheck("ips_box_editor_open", pm()->openForEdit(st, s.feature), {})) return;
        uxNext(16); return;
    case 16:
        if (uxTypeDim("box", "length", "1mm", true)) uxNext(17, 0);
        return;
    case 17:
        if (clickOk()) uxNext(18, 0);
        return;
    case 18:
        if (!idle()) return;
        if (!uxCheck("ips_explicit_mm_is_one_mm", !pm()->active() &&
                     std::abs(value("length") - 1.0) < 1e-6,
                     {{"feature", current()}, {"status", st.docMirror.featureStatus()}})) return;
        if (!uxCheck("overflow_editor_open", pm()->openForEdit(st, s.feature), {})) return;
        s.baseline = current(); uxNext(19); return;
    case 19:
        if (uxTypeDim("box", "length", "1e308in", true)) uxNext(20, 0);
        return;
    case 20:
        if (clickOk()) uxNext(21, 4);
        return;
    case 21:
        if (!uxCheck("ips_overflow_refused", pm()->active() && uxInlineError() &&
                     current() == s.baseline, {{"feature", current()},
                                               {"items", ui::audit::observedItems()}})) return;
        shoot("ips_overflow"); uxNext(22); return;
    case 22:
        if (clickCancel()) uxNext(23);
        return;
    case 23:
        if (!idle() || pm()->active()) return;
        st.settings.units = Units::MMGS;
        if (!uxCheck("cancel_after_invalid_input", current() == s.baseline, {{"feature", current()}}))
            return;
        if (!uxCheck("numeric_editor_open", pm()->openForEdit(st, s.feature), {})) return;
        uxNext(230); return;
    case 230:
        if (uxTypeNumeric("box", "length", "4.5")) {
            // Change document display units while the original MMGS editor still owns its buffer.
            st.settings.units = Units::IPS;
            uxNext(231, 0);
        }
        return;
    case 231:
        if (clickOk()) uxNext(232, 0);
        return;
    case 232:
        if (!idle()) return;
        if (!uxCheck("numeric_entry_keeps_original_units_on_switch",
                     !pm()->active() && std::abs(value("length") - 4.5) < 1e-6,
                     {{"feature", current()}, {"units_after_edit", "IPS"}})) return;
        if (!uxCheck("invalid_numeric_editor_open", pm()->openForEdit(st, s.feature), {})) return;
        s.baseline = current();
        uxNext(233); return;
    case 233:
        if (uxTypeNumeric("box", "length", "1e+")) uxNext(234, 0);
        return;
    case 234:
        if (clickOk()) uxNext(235, 4);
        return;
    case 235:
        if (!uxCheck("malformed_numeric_immediate_ok_refused", pm()->active() &&
                     uxInlineError() && current() == s.baseline,
                     {{"feature", current()}, {"items", ui::audit::observedItems()}})) return;
        st.settings.units = Units::MMGS;
        uxNext(236); return;
    case 236:
        if (!uxCheck("unit_switch_preserves_invalid_numeric_edit",
                     pm()->active() && uxInlineError() && current() == s.baseline,
                     {{"feature", current()}, {"items", ui::audit::observedItems()}})) return;
        shoot("numeric_invalid_unit_switch"); uxNext(237); return;
    case 237:
        if (clickCancel()) uxNext(238, 0);
        return;
    case 238:
        if (!idle() || pm()->active()) return;
        if (!uxCheck("rejection_editor_open", pm()->openForEdit(st, s.feature), {})) return;
        s.baseline = current(); uxNext(24); return;
    case 24:
        if (uxTypeDim("box", "length", "12mm", true)) uxNext(25, 0);
        return;
    case 25:
        if (s.input.key(ImGuiKey_Enter)) uxNext(26, 0);
        return;
    case 26:
        if (!idle() || std::abs(value("length") - 12.0) > 1e-6) return;
        // The callback drains before this tick; inspect a frame rendered after that drain.
        uxNext(261, 0); return;
    case 261:
        if (!idle() || std::abs(value("length") - 12.0) > 1e-6) return;
        if (pipingNow() - s.stepStart < 0.6) return;   // the line waits for the form to settle
        if (!uxEnsurePmStatus("preview_up_to_date_rendered", "Preview up to date")) return;
        if (!uxCheck("real_preview_before_rejection", pm()->active(), {{"feature", current()}})) return;
        uxNext(27); return;
    case 27:
        if (uxTypeDim("box", "length", "=ux_missing_variable", true)) {
            s.sawAcceptPending = s.sawPreviewPending = false;
            uxNext(28, 0);
        }
        return;
    case 28:
        if (clickOk()) uxNext(29, 0);
        return;
    case 29:
        if (!idle()) return;
        // The observed item snapshot still belongs to the frame before the rejection callback.
        uxNext(291, 0); return;
    case 291:
        if (!idle()) return;
        if (!uxEnsurePmStatus("preview_failed_rendered", "Preview failed")) return;
        if (!uxCheck("known_worker_rejection_keeps_form_open",
                     pm()->active() && !pm()->previewError().empty() &&
                     std::abs(value("length") - 12.0) < 1e-6 && s.sawAcceptPending,
                     {{"feature", current()}, {"error", pm()->previewError()},
                      {"status", st.docMirror.featureStatus()}, {"pending_observed", s.sawAcceptPending}}))
            return;
        shoot("worker_rejection"); uxNext(30); return;
    case 30:
        if (clickCancel()) uxNext(31, 0);
        return;
    case 31:
        if (!idle() || pm()->active()) return;
        if (!uxCheck("cancel_after_known_rejection_restores_checkpoint",
                     current() == s.baseline, {{"before", s.baseline}, {"after", current()}})) return;
        uxNext(100); return;
    case 100: {
        // A real datum feature gives the editor an existing reference and checkpoint.
        const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "plane"}, {"name", "UX offset plane"},
                {"params", {{"method", "offset"}, {"offset", 10.0}}},
                {"refs", {{"base", "plane.top"}}}}}}
        }));
        s.feature = result.id_map.is_object() ? result.id_map.value("$0", std::string()) : "";
        if (!uxCheck("offset_plane_fixture", result.ok && !s.feature.empty() &&
                     pm()->openForEdit(st, s.feature),
                     {{"tree", result.tree}, {"status", result.feature_status},
                      {"error", result.error_message}})) return;
        uxNext(101); return;
    }
    case 101:
        if (uxTypeDim("plane", "offset", "-5mm", true)) uxNext(102, 0);
        return;
    case 102:
        if (clickOk()) uxNext(103, 0);
        return;
    case 103:
        if (!idle()) return;
        if (!uxCheck("signed_plane_offset", !pm()->active() && std::abs(value("offset") + 5.0) < 1e-6 &&
                     !st.docMirror.refDatums().empty(),
                     {{"feature", current()}, {"datums", st.docMirror.refDatums()},
                      {"status", st.docMirror.featureStatus()}})) return;
        s.secondary = s.feature;
        if (!uxCheck("zero_plane_editor", pm()->openForEdit(st, s.feature), {})) return;
        uxNext(104); return;
    case 104:
        if (uxTypeDim("plane", "offset", "0mm", true)) uxNext(105, 0);
        return;
    case 105:
        if (clickOk()) uxNext(106, 0);
        return;
    case 106: {
        if (!idle()) return;
        if (!uxCheck("zero_plane_offset", !pm()->active() && std::abs(value("offset")) < 1e-6,
                     {{"feature", current()}, {"datums", st.docMirror.refDatums()},
                      {"status", st.docMirror.featureStatus()}})) return;
        // The midpoint is between parallel, distinct real datum planes.
        const auto second = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "plane"}, {"name", "UX parallel plane"},
                {"params", {{"method", "offset"}, {"offset", 12.0}}},
                {"refs", {{"base", "plane.top"}}}}}}
        }));
        s.secondary = second.id_map.is_object() ? second.id_map.value("$0", std::string()) : "";
        const auto middle = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "plane"}, {"name", "UX mid plane"},
                {"params", {{"method", "midplane"}}},
                {"refs", {{"base", "plane.top"}, {"second", s.secondary}}}}}}
        }));
        s.feature = middle.id_map.is_object() ? middle.id_map.value("$0", std::string()) : "";
        if (!uxCheck("midplane_reference_fixture", second.ok && middle.ok && !s.feature.empty() &&
                     pm()->openForEdit(st, s.feature),
                     {{"second_status", second.feature_status}, {"middle_status", middle.feature_status},
                      {"error", middle.error_message}})) return;
        uxNext(107); return;
    }
    case 107:
        if (uxFieldClick("plane", "flip", "##chk")) uxNext(108, 0);
        return;
    case 108:
        if (clickOk()) uxNext(109, 0);
        return;
    case 109:
        if (!idle()) return;
        if (!uxCheck("midplane_reference_ready", !pm()->active() && current().is_object() &&
                     current().value("params", nlohmann::json::object()).value("method", "") == "midplane" &&
                     current()["params"].value("flip", false),
                     {{"feature", current()}, {"status", st.docMirror.featureStatus()},
                      {"datums", st.docMirror.refDatums()}})) return;
        uxNext(1091); return;
    case 1091: {
        nlohmann::json points = nlohmann::json::array();
        for (int i = 1; i <= 3; ++i) {
            const auto raw = st.docMirror.resolvePick(st.worker, 1, "vertex", i, error);
            const auto point = nlohmann::json::parse(raw, nullptr, false);
            if (point.is_object()) points.push_back(point);
        }
        const auto plane = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "plane"}, {"name", "UX three point plane"},
                {"params", {{"method", "three_point"}}}, {"refs", {{"points", points}}}}}}
        }));
        s.feature = plane.id_map.is_object() ? plane.id_map.value("$0", std::string()) : "";
        if (!uxCheck("three_point_plane_fixture", points.size() == 3 && plane.ok &&
                     !s.feature.empty() && pm()->openForEdit(st, s.feature),
                     {{"points", points}, {"status", plane.feature_status},
                      {"error", plane.error_message}})) return;
        uxNext(1092); return;
    }
    case 1092:
        if (uxFieldClick("plane", "flip", "##chk")) uxNext(1093, 0);
        return;
    case 1093:
        if (clickOk()) uxNext(1094, 0);
        return;
    case 1094:
        if (!idle()) return;
        if (!uxCheck("three_point_plane_reference_ready", !pm()->active() &&
                     current().value("params", nlohmann::json::object()).value("method", "") == "three_point" &&
                     current()["params"].value("flip", false),
                     {{"feature", current()}, {"status", st.docMirror.featureStatus()},
                      {"datums", st.docMirror.refDatums()}})) return;
        if (!uxOpenExtrudeCancelFixture(st)) return;
        uxNext(110); return;
    case 110:
        if (uxFieldClick("extrude", "draft_outward", "##chk")) uxNext(111);
        return;
    case 111:
        if (!uxCheck("draft_angle_appears_for_blind",
                     uxField("extrude", "draft", "##dim") != nullptr,
                     {{"items", ui::audit::observedItems()}})) return;
        {
            const auto* draftDirection = uxField("extrude", "draft_outward", "##chk");
            if (!uxCheck("extrude_draft_direction_authored", draftDirection &&
                         draftDirection->value("checkable", false) && draftDirection->value("checked", false),
                         {{"item", draftDirection ? *draftDirection : nlohmann::json()}})) return;
        }
        if (uxFieldClick("extrude", "end", "##combo")) uxNext(112);
        return;
    case 112:
        if (!s.pointer.active && !uxCheck("unsupported_extrude_direction_one_options_absent",
                     !shotItem("Up To Next", false, "##Combo") &&
                     !shotItem("Up To Body", false, "##Combo") &&
                     shotItem("Through All", false, "##Combo"),
                     {{"items", ui::audit::observedItems()}})) return;
        if (uxClick("Through All", "##Combo")) uxNext(113);
        return;
    case 113:
        if (!uxCheck("nested_draft_hidden_with_controller",
                     !uxField("extrude", "draft_outward", "##chk") &&
                     !uxField("extrude", "draft", "##dim"),
                     {{"items", ui::audit::observedItems()}})) return;
        if (uxEnsureGroup("Direction 2")) uxNext(1131);
        return;
    case 1131:
        if (uxFieldClick("extrude", "end2", "##combo")) uxNext(114);
        return;
    case 114:
        if (!uxCheck("unsupported_extrude_direction_two_options_absent",
                     shotItem("Blind", false, "##Combo") &&
                     shotItem("Through All", false, "##Combo") &&
                     !shotItem("Up To Next", false, "##Combo") &&
                     !shotItem("Up To Plane/Surface", false, "##Combo") &&
                     !shotItem("Up To Body", false, "##Combo"),
                     {{"items", ui::audit::observedItems()}})) return;
        shoot("extrude_options"); uxNext(1141, 0); return;
    case 1141:
        if (s.input.key(ImGuiKey_Escape)) uxNext(1142, 0);
        return;
    case 1142:
        if (!uxCheck("extrude_popup_escape_keeps_form_and_hidden_draft",
                     pm()->active() && pm()->activeFormType() == "extrude" &&
                     !ImGui::IsPopupOpen(nullptr,
                         ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
                     !uxField("extrude", "draft_outward", "##chk") &&
                     !uxField("extrude", "draft", "##dim"),
                     {{"items", ui::audit::observedItems()},
                      {"tree", st.docMirror.tree()}})) return;
        uxNext(11421, 0); return;
    case 11421:
        if (uxFieldClick("extrude", "end", "##combo")) uxNext(11422);
        return;
    case 11422:
        if (uxClick("Blind", "##Combo")) uxNext(11423);
        return;
    case 11423: {
        const auto* check = uxField("extrude", "draft_outward", "##chk");
        const nlohmann::json direction = check ? *check : nlohmann::json();
        const auto* angle = uxField("extrude", "draft", "##dim");
        if (!uxCheck("extrude_popup_escape_preserves_authored_draft",
                     pm()->active() && direction.is_object() &&
                     direction.value("checkable", false) && direction.value("checked", false) && angle,
                     {{"draft_direction", direction}, {"draft_angle", angle ? *angle : nlohmann::json()}}))
            return;
        uxNext(115); return;
    }
    case 115:
        if (clickCancel()) {
            const auto action = s.report["actions"].back();
            if (!uxCheck("extrude_cancel_pointer_completed_once",
                         action.value("target", std::string()) == "##pm_cancel" &&
                         action.value("press_events", 0) == 1 &&
                         action.value("release_events", 0) == 1 && action.value("completed", false),
                         {{"action", action}})) return;
            uxNext(116, 0);
        }
        return;
    case 116:
        if (!idle() || pm()->active()) return;
        if (!uxExtrudeCancelRestored(st, "extrude_cancel_restores_native_baseline") ||
            !uxOpenExtrudeCancelFixture(st)) return;
        uxNext(1162); return;
    case 1162:
        if (uxFieldClick("extrude", "end", "##combo")) uxNext(1163);
        return;
    case 1163:
        if (s.input.key(ImGuiKey_Escape)) uxNext(1164, 0);
        return;
    case 1164:
        if (!uxCheck("extrude_first_escape_only_dismisses_popup",
                     pm()->active() && pm()->activeFormType() == "extrude" &&
                     !ImGui::IsPopupOpen(nullptr,
                         ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel),
                     {{"items", ui::audit::observedItems()}})) return;
        uxNext(1165); return;
    case 1165:
        if (s.input.key(ImGuiKey_Escape)) uxNext(1166, 0);
        return;
    case 1166:
        if (!idle() || pm()->active()) return;
        if (!uxExtrudeCancelRestored(st, "extrude_second_escape_cancels_to_native_baseline")) return;
        uxNext(1161, 0); return;
    case 1159:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        uxNext(1161); return;
    case 1161: {
        if (!uxNewBox(st, "UX hole blank")) return;
        const auto result = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "hole"}, {"name", "UX custom hole"},
                {"params", {{"style", "simple"}, {"standard", "custom"}, {"diameter", 8.0},
                            {"end", "through_all"}}},
                {"refs", {{"face", {{"of", "face"}, {"side", "top"}}}}}}}}
        }));
        s.feature = result.id_map.is_object() ? result.id_map.value("$0", std::string()) : "";
        if (!uxCheck("custom_hole_fixture", result.ok && !s.feature.empty() &&
                     pm()->openForEdit(st, s.feature),
                     {{"status", result.feature_status}, {"error", result.error_message}})) return;
        uxNext(117); return;
    }
    case 117:
        if (uxFieldClick("hole", "standard", "##combo")) uxNext(118);
        return;
    case 118:
        if (uxClick("M3", "##Combo")) uxNext(119, 0);
        return;
    case 119:
        if (clickOk()) uxNext(120, 0);
        return;
    case 120: {
        if (!idle()) return;
        const auto f = current();
        const auto mass = uxMass(st);
        const auto params = f.value("params", nlohmann::json::object());
        const double volume = mass.value("volume_mm3", 0.0);
        const double expected = 24000.0 - 3.141592653589793 * 1.7 * 1.7 * 20.0;
        if (!uxCheck("hole_standard_clears_custom_diameter_and_cuts",
                     !pm()->active() && params.value("standard", "") == "M3" &&
                     !params.contains("diameter") && uxSolid(mass) &&
                     std::abs(volume - expected) < 2.0,
                     {{"feature", f}, {"mass", mass}, {"expected_volume", expected},
                      {"status", st.docMirror.featureStatus()}})) return;
        shoot("hole_standard"); uxNext(121); return;
    }
    case 121: {
        const bool created = st.docMirror.newPart(st.worker, error);
        if (!uxCheck("thread_private_part", created, {{"error", error}}))
            return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        const auto cylinder = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "cylinder"}, {"name", "UX threaded shaft"},
                {"params", {{"radius", 6.0}, {"height", 10.0}, {"centered", true}}}}}}
        }));
        s.unthreadedMass = uxMass(st);
        if (!uxCheck("thread_unthreaded_baseline", cylinder.ok && uxSolid(s.unthreadedMass),
                     {{"mass", s.unthreadedMass}, {"status", cylinder.feature_status}})) return;
        nlohmann::json face;
        for (int i = 1; i <= 12; ++i) {
            const auto raw = st.docMirror.resolvePick(st.worker, 1, "face", i, error);
            const auto candidate = nlohmann::json::parse(raw, nullptr, false);
            if (candidate.is_object() && candidate.value("surf", "") == "cylinder") {
                face = candidate; break;
            }
        }
        if (!uxCheck("thread_cylindrical_face", cylinder.ok && face.is_object(),
                     {{"status", cylinder.feature_status}, {"selector", face}, {"error", error}})) return;
        const auto thread = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "thread"}, {"name", "UX thread"},
                {"params", {{"size", "M12"}, {"mode", "cut"}, {"style", "external"},
                            {"turns", "3"}, {"preview", true}}},
                {"refs", {{"target_face", face}}}}}}
        }));
        s.feature = thread.id_map.is_object() ? thread.id_map.value("$0", std::string()) : "";
        const bool loaded = thread.ok && !thread.aicm_path.empty() &&
                            st.loadDocMesh(thread.aicm_path, error);
        s.previewMass = uxMass(st);
        if (!uxCheck("thread_real_preview_fixture", loaded && uxSolid(s.previewMass) &&
                     !s.feature.empty() && pm()->openForEdit(st, s.feature),
                     {{"feature", current()}, {"mass", s.previewMass},
                      {"status", thread.feature_status}, {"error", thread.error_message}})) return;
        uxNext(122); return;
    }
    case 122:
        if (uxFieldClick("thread", "custom_size", "##chk")) uxNext(123, 0);
        return;
    case 123: {
        if (!idle()) return;
        const auto f = current();
        const auto params = f.value("params", nlohmann::json::object());
        if (!uxCheck("thread_custom_clears_standard_during_real_preview",
                     pm()->active() && !params.contains("size") && params.value("preview", false),
                     {{"feature", f}, {"status", st.docMirror.featureStatus()},
                      {"error", pm()->previewError()}})) return;
        uxNext(1231); return;
    }
    case 1231:
        if (uxEnsureGroup("Advanced")) uxNext(1233);
        return;
    case 1233:
        if (uxClearText("thread", "turns")) uxNext(1232, 0);
        return;
    case 1232: {
        if (!idle()) return;
        const auto f = current();
        const auto params = f.value("params", nlohmann::json::object());
        if (!uxCheck("thread_cleared_optional_turns",
                     pm()->active() && !params.contains("turns") && !params.contains("size") &&
                     params.value("preview", false),
                     {{"feature", f}, {"status", st.docMirror.featureStatus()},
                      {"error", pm()->previewError()}})) return;
        s.previewMass = uxMass(st);
        s.sawAcceptPending = s.sawPreviewPending = s.sawPendingTogether = false;
        uxNext(124, 0); return;
    }
    case 124:
        if (clickOk()) uxNext(125, 0);
        return;
    case 125: {
        if (!idle()) return;
        const auto f = current();
        const auto params = f.value("params", nlohmann::json::object());
        const auto mass = uxMass(st);
        const auto status = uxStatus(st.docMirror.featureStatus(), s.feature);
        const double volume = mass.value("volume_mm3", 0.0);
        const double previewVolume = s.previewMass.value("volume_mm3", 0.0);
        const double unthreadedVolume = s.unthreadedMass.value("volume_mm3", 0.0);
        const std::string warning = status.is_object() && status.contains("warning") &&
                                    status["warning"].is_string()
            ? status["warning"].get<std::string>() : std::string();
        if (!uxCheck("thread_final_replaces_proxy_with_geometry",
                     !pm()->active() && s.sawAcceptPending && s.sawPendingTogether &&
                     !params.contains("preview") &&
                     !params.contains("size") && uxSolid(mass) && status.is_object() &&
                     status.value("ok", false) &&
                     std::abs(volume - previewVolume) > 1e-4 && uxSolid(s.unthreadedMass) &&
                     volume < unthreadedVolume - 1e-4 &&
                     warning.find("left the body unthreaded") == std::string::npos &&
                     warning.find("thread: degenerate size") == std::string::npos,
                     {{"feature", f}, {"final_mass", mass}, {"preview_mass", s.previewMass},
                      {"unthreaded_mass", s.unthreadedMass}, {"warning", warning},
                      {"status", status}, {"pending_observed", s.sawAcceptPending},
                      {"active_accept_and_rebuild_observed", s.sawPendingTogether}})) return;
        if (s.regressionCase == "hole_thread") {
            uxRegressionDone("hole_thread", 200); return;
        }
        shoot("thread_final"); uxNext(200); return;
    }
    case 199:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.settings.units = Units::MMGS;
        st.workspaceDir = std::filesystem::absolute(s.dir).string();
        if (!uxNewBox(st, "Command availability part")) return;
        s.partTab = st.activeTab;
        s.part = st.docMirror.docId();
        uxNext(200); return;
    default:
        commands();
    }
}

void UxQualityFrame::commands() {
    auto& st = app;
    auto& s = shot;
    std::string error;
    switch (s.step) {
    case 200: {
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        const bool created = st.docMirror.newPart(st.worker, error);
        if (!uxCheck("empty_part_created", created, {{"error", error}}))
            return;
        st.clearViewportForNewDoc(); st.addDocTab(false);
        s.secondary = st.docMirror.docId();
        st.ribbonTab = AppState::RT_Sketch;
        uxNext(201, 8); return;
    }
    case 201:
        if (!uxContext(st, "empty_part", {{"sketch_new", true}, {"sk_line", false},
                {"sketch_exit", false}, {"asm_insert", false}, {"sim_new_motion", false},
                {"sm_flat_pattern", false}, {"sm_export_flat_dxf", false}})) return;
        s.revision = st.docMirror.revision();
        shoot("empty_sketch_disabled"); uxNext(202); return;
    case 202:
        if (uxClickItem("sk_line", "##RibbonBar", [&]() { return uxRibbonItem("sk_line"); })) uxNext(203);
        return;
    case 203: {
        if (!uxCheck("ribbon_disabled_sketch_tool_refuses_click",
                     !st.sketchMode->active() && st.docMirror.revision() == s.revision &&
                     !st.propertyManager->active(),
                     {{"revision", st.docMirror.revision()}, {"items", ui::audit::observedItems()}}))
            return;
        const auto center = ui::commandAvailability("sk_rect_center", ui::commandContext(st));
        const auto shown = ui::ribbonCommandAvailability("sk_rect_center");
        const auto* face = uxRibbonItem("sk_rect_corner");
        const auto* drop = uxRibbonDropItem("sk_rect_corner");
        if (!uxCheck("split_disabled_face_and_caret_rendered",
                     center.visible && !center.enabled && center.reason &&
                     shown.visible && !shown.enabled && face && drop &&
                     face->value("visible", false) && drop->value("visible", false),
                     {{"reason", center.reason ? center.reason : ""},
                      {"face", face ? *face : nlohmann::json()},
                      {"caret", drop ? *drop : nlohmann::json()}})) return;
        // The guarded dispatcher emits this reason if a disabled face is sent to it.
        // Enable real toast collection briefly so no-dispatch is observable too.
        s.baseline = {{"tree", st.docMirror.tree()}, {"doc_id", st.docMirror.docId()},
                      {"face_reason", center.reason}, {"suppress_toasts", st.suppressToasts},
                      {"face_toasts_before", uxReasonToastCount(st, center.reason)}};
        st.suppressToasts = false;
        uxNext(2031, 0); return;
    }
    case 2031:
        if (uxClickOwned("split_disabled_face_press_owned", "sk_rect_corner_face", "##RibbonBar",
                         [&]() { return uxRibbonItem("sk_rect_corner"); })) uxNext(2032);
        return;
    case 2032: {
        const int toasts = uxReasonToastCount(st, s.baseline["face_reason"].get<std::string>());
        st.suppressToasts = s.baseline["suppress_toasts"].get<bool>();
        if (!uxCheck("split_disabled_face_refuses_click",
                     toasts == s.baseline["face_toasts_before"] &&
                     st.docMirror.docId() == s.secondary && st.docMirror.revision() == s.revision &&
                     st.docMirror.tree() == s.baseline["tree"] && !st.sketchMode->active() &&
                     !st.sketchPlanePickActive && !pm()->active(),
                     {{"revision", st.docMirror.revision()}, {"tree", st.docMirror.tree()},
                      {"reason_toasts_before", s.baseline["face_toasts_before"]},
                      {"reason_toasts_after", toasts}})) return;
        if (!uxCheck("split_escape_pm_open",
                     pm()->openForCommand(st, "extrude_boss") && pm()->active(),
                     {{"revision", st.docMirror.revision()}})) return;
        uxNext(2033, 8); return;
    }
    case 2033:
        if (uxClickOwned("split_caret_press_owned", "sk_rect_corner_caret", "##RibbonBar",
                         [&]() { return uxRibbonDropItem("sk_rect_corner"); })) uxNext(2034);
        return;
    case 2034: {
        const auto* centerRow = uxRibbonPopupRow("sk_rect_center", "##fr");
        const nlohmann::json center = centerRow ? *centerRow : nlohmann::json();
        const auto* cornerRow = uxRibbonPopupRow("sk_rect_corner", "##fr");
        const nlohmann::json corner = cornerRow ? *cornerRow : nlohmann::json();
        const auto availability = ui::commandAvailability("sk_rect_corner", ui::commandContext(st));
        if (!uxCheck("split_disabled_face_caret_opens_real_variants",
                     center.is_object() && center.value("visible", false) &&
                     corner.is_object() && corner.value("visible", false) &&
                     availability.visible && !availability.enabled && availability.reason &&
                     pm()->active() && pm()->activeFormType() == "extrude",
                     {{"center", center}, {"corner", corner},
                      {"reason", availability.reason ? availability.reason : ""}})) return;
        s.baseline["hover_item"] = corner;
        s.baseline["hover_reason"] = availability.reason;
        s.baseline["hover_frames"] = 0;
        uxNext(2035, 0); return;
    }
    case 2035:
        if (uxHoverUnavailable("split_disabled_variant_hover_reason")) {
            shoot("split_disabled_variant"); uxNext(2036, 0);
        }
        return;
    case 2036:
        if (uxClickOwned("split_disabled_variant_press_owned", "sk_rect_corner_variant", "##Popup_",
                         [&]() { return uxRibbonPopupRow("sk_rect_corner", "##fr"); })) uxNext(2037);
        return;
    case 2037:
        if (!uxCheck("split_disabled_variant_refuses_click",
                     uxRibbonPopupRow("sk_rect_corner", "##fr") &&
                     st.docMirror.docId() == s.secondary && st.docMirror.revision() == s.revision &&
                     st.docMirror.tree() == s.baseline["tree"] && !st.sketchMode->active() &&
                     !st.sketchPlanePickActive && pm()->active() && pm()->activeFormType() == "extrude",
                     {{"revision", st.docMirror.revision()}, {"tree", st.docMirror.tree()}})) return;
        uxNext(2038, 0); return;
    case 2038:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2039);
        return;
    case 2039: {
        if (!uxCheck("split_popup_escape_closes",
                     !uxRibbonPopupRow("sk_rect_corner", "##fr") && pm()->active() &&
                     pm()->activeFormType() == "extrude" &&
                     st.docMirror.revision() == s.revision &&
                     st.docMirror.tree() == s.baseline["tree"],
                     {{"pm_active", pm()->active()}, {"revision", st.docMirror.revision()}}))
            return;
        shoot("split_escape_keeps_form"); uxNext(20391, 0); return;
    }
    case 20391:
        if (s.input.key(ImGuiKey_Escape)) uxNext(20392, 4);
        return;
    case 20392: {
        if (!idle()) return;
        if (!uxCheck("split_second_escape_cancels_form",
                     !pm()->active() && st.docMirror.revision() == s.revision &&
                     st.docMirror.tree() == s.baseline["tree"],
                     {{"pm_active", pm()->active()}, {"revision", st.docMirror.revision()}})) return;
        int width = 0, height = 0;
        glfwGetWindowSize(st.win, &width, &height);
        if (!uxCheck("overflow_window_size_available", width > 0 && height > 0,
                     {{"width", width}, {"height", height}})) return;
        const int narrow = std::max(320, static_cast<int>(480.0f * ui::uiScale));
        s.baseline["window_width"] = width;
        s.baseline["window_height"] = height;
        s.baseline["narrow_width"] = narrow;
        uxSetWindowSize(st.win, narrow, height);
        uxNext(2040, 12); return;
    }
    case 2040: {
        int width = 0, height = 0;
        glfwGetWindowSize(st.win, &width, &height);
        const auto* chevron = shotItem("##chev", true, "##RibbonBar");
        if (!uxCheck("overflow_narrow_window_reflows_real_ribbon",
                     width == s.baseline["narrow_width"] &&
                     static_cast<int>(ImGui::GetIO().DisplaySize.x) == width &&
                     !uxRibbonItem("sk_line") && chevron,
                     {{"width", width}, {"height", height},
                      {"display_width", ImGui::GetIO().DisplaySize.x},
                      {"chevron", chevron ? *chevron : nlohmann::json()}})) return;
        uxNext(2041, 0); return;
    }
    case 2041:
        if (uxClickOwned("overflow_chevron_press_owned", "##chev", "##RibbonBar",
                         [&]() { return shotItem("##chev", true, "##RibbonBar"); })) uxNext(2042);
        return;
    case 2042: {
        const auto* row = uxRibbonPopupRow("sk_line", "##ovrow");
        if (!row || !row->value("visible", false)) {
            shotScrollTo("sk_line", "##Popup_", true, row); return;
        }
        const auto availability = ui::commandAvailability("sk_line", ui::commandContext(st));
        const auto shown = ui::ribbonCommandAvailability("sk_line");
        if (!uxCheck("overflow_disabled_row_rendered",
                     availability.visible && !availability.enabled && availability.reason &&
                     shown.visible && !shown.enabled,
                     {{"row", *row}, {"reason", availability.reason ? availability.reason : ""}}))
            return;
        s.baseline["hover_item"] = *row;
        s.baseline["hover_reason"] = availability.reason;
        s.baseline["hover_frames"] = 0;
        uxNext(2043, 0); return;
    }
    case 2043:
        if (uxHoverUnavailable("overflow_disabled_row_hover_reason")) {
            shoot("overflow_disabled_row"); uxNext(2044, 0);
        }
        return;
    case 2044:
        if (uxClickOwned("overflow_disabled_row_press_owned", "sk_line_overflow", "##Popup_",
                         [&]() { return uxRibbonPopupRow("sk_line", "##ovrow"); })) uxNext(2045);
        return;
    case 2045:
        if (!uxCheck("overflow_disabled_click_no_mutation",
                     uxRibbonPopupRow("sk_line", "##ovrow") &&
                     st.docMirror.docId() == s.secondary && st.docMirror.revision() == s.revision &&
                     st.docMirror.tree() == s.baseline["tree"] && !st.sketchMode->active() &&
                     !st.sketchPlanePickActive && !pm()->active(),
                     {{"revision", st.docMirror.revision()}, {"tree", st.docMirror.tree()}})) return;
        uxNext(2046, 0); return;
    case 2046:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2047);
        return;
    case 2047:
        if (!uxCheck("overflow_popup_escape_closes", !uxRibbonPopupRow("sk_line", "##ovrow"), {}))
            return;
        uxSetWindowSize(st.win, s.baseline["window_width"].get<int>(),
                          s.baseline["window_height"].get<int>());
        uxNext(2048, 12); return;
    case 2048: {
        int width = 0, height = 0;
        glfwGetWindowSize(st.win, &width, &height);
        if (!uxCheck("overflow_restores_window",
                     width == s.baseline["window_width"] && height == s.baseline["window_height"] &&
                     static_cast<int>(ImGui::GetIO().DisplaySize.x) == width,
                     {{"width", width}, {"height", height}})) return;
        st.showCommandSearch = true;
        uxNext(204, 5); return;
    }
    case 204:
        if (!shotItem("##csq")) return;
        ImGui::GetIO().AddInputCharactersUTF8("Exit Sketch");
        uxNext(205); return;
    case 205:
        if (s.input.key(ImGuiKey_Enter)) uxNext(206);
        return;
    case 206: {
        const auto availability = ui::commandAvailability("sketch_exit", ui::commandContext(st));
        if (!uxCheck("search_enter_refuses_disabled_command",
                     st.showCommandSearch && !st.sketchMode->active() &&
                     st.docMirror.revision() == s.revision && !availability.enabled &&
                     availability.reason && shotItem(availability.reason, true, "Search##CommandSearch"),
                     {{"reason", availability.reason ? availability.reason : ""},
                      {"items", ui::audit::observedItems()}, {"revision", st.docMirror.revision()}}))
            return;
        shoot("search_disabled"); uxNext(207); return;
    }
    case 207:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2071);
        return;
    case 2071: {
        if (!uxCheck("search_closed", !st.showCommandSearch, {})) return;
        st.selection.clear();
        st.selectedFeatureId.clear();
        ImVec2 lo, hi;
        if (!uxCheck("model_viewport_for_shortcut", ui::viewportClearRect(lo, hi), {})) return;
        s.input.point = ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
        ImGui::GetIO().AddMousePosEvent(s.input.point.x, s.input.point.y);
        uxNext(2072); return;
    }
    case 2072:
        if (s.input.key(ImGuiKey_S)) uxNext(20721);
        return;
    case 20721: {
        if (!uxCheckShortcutRendered(st, "shortcut_model_bar_rendered", 0, "sketch_new"))
            return;
        shoot("shortcut_model_bar"); uxNext(2073, 0); return;
    }
    case 2073:
        if (uxClickShortcut(0, "model")) uxNext(2074);
        return;
    case 2074:
        if (!uxCheck("shortcut_model_opens_real_sketch_plane_picker",
                     st.sketchPlanePickActive && !st.sketchMode->active() &&
                     st.docMirror.revision() == s.revision,
                     {{"plane_pick_active", st.sketchPlanePickActive},
                      {"revision", st.docMirror.revision()}, {"items", ui::audit::observedItems()}}))
            return;
        shoot("shortcut_model_plane_picker"); uxNext(2075); return;
    case 2075:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2076);
        return;
    case 2076:
        if (!uxCheck("shortcut_model_plane_picker_cancelled", !st.sketchPlanePickActive &&
                     !st.sketchMode->active() && st.docMirror.revision() == s.revision,
                     {{"revision", st.docMirror.revision()}})) return;
        uxNext(208); return;
    case 208: {
        const auto fid = st.sketchMode->createSketchOnPlane(st, "plane.top");
        if (!uxCheck("enter_actual_2d_sketch", !fid.empty() && st.sketchMode->active(),
                     {{"sketch", fid}, {"tree", st.docMirror.tree()}})) return;
        uxNext(209, 8); return;
    }
    case 209:
        if (!uxCheck("first_sketch_viewport_ready", !ui::tabModelLoading(st),
                     {{"revision", st.docMirror.revision()}, {"has_mesh", st.hasDocMesh}})) return;
        if (!uxContext(st, "sketch2d", {{"sketch_new", false}, {"sk_line", true},
                {"sk_fix", false}, {"sk_construction", false}, {"sk_convert_ent", true},
                {"sk3d_line", false}})) return;
        {
            ImVec2 lo, hi;
            if (!uxCheck("sketch_viewport_for_shortcut", ui::viewportClearRect(lo, hi), {})) return;
            s.input.point = ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
            ImGui::GetIO().AddMousePosEvent(s.input.point.x, s.input.point.y);
        }
        uxNext(210); return;
    case 210:
        if (s.input.key(ImGuiKey_S)) uxNext(2101);
        return;
    case 2101: {
        if (!uxCheckShortcutRendered(st, "shortcut_2d_bar_rendered", 0, "sk_line"))
            return;
        shoot("shortcut_2d_bar"); uxNext(211, 0); return;
    }
    case 211:
        if (uxClickShortcut(0, "2d")) uxNext(212);
        return;
    case 212:
        if (!uxCheck("shortcut_2d_activates_real_line_tool",
                     st.sketchMode->active() &&
                     std::string(st.sketchMode->activeToolCmd()) == "sk_line",
                     {{"active_tool", st.sketchMode->activeToolCmd()},
                      {"items", ui::audit::observedItems()}})) return;
        shoot("shortcut_2d_line"); uxNext(2121); return;
    case 2121:
        if (uxClickOwned("finish_split_caret_press_owned", "sketch_exit_caret", "##RibbonBar",
                         [&]() { return uxRibbonDropItem("sketch_exit"); })) uxNext(2122);
        return;
    case 2122: {
        const auto* row = shotItem("##fr", true, "##Popup_");
        if (!uxCheck("finish_split_popup_over_active_tool",
                     row && st.sketchMode->active() &&
                     std::string(st.sketchMode->activeToolCmd()) == "sk_line",
                     {{"row", row ? *row : nlohmann::json()},
                      {"active_tool", st.sketchMode->activeToolCmd()}})) return;
        s.baseline["sketch_tree"] = st.docMirror.tree();
        s.baseline["sketch_revision"] = st.docMirror.revision();
        uxNext(2123, 0); return;
    }
    case 2123:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2124);
        return;
    case 2124:
        if (!uxCheck("finish_split_escape_preserves_active_tool",
                     !shotItem("##fr", true, "##Popup_") && st.sketchMode->active() &&
                     std::string(st.sketchMode->activeToolCmd()) == "sk_line" &&
                     st.docMirror.revision() == s.baseline["sketch_revision"] &&
                     st.docMirror.tree() == s.baseline["sketch_tree"],
                     {{"active_tool", st.sketchMode->activeToolCmd()},
                      {"revision", st.docMirror.revision()}})) return;
        uxNext(21241, 0); return;
    // Esc ladder (2D): armed tool -> disarm only; then (nothing armed/selected, no edits) -> Finish.
    case 21241:
        if (s.input.key(ImGuiKey_Escape)) uxNext(21242);
        return;
    case 21242:
        if (!uxCheck("sketch_escape_disarms_tool_without_leaving",
                     st.sketchMode->active() && std::string(st.sketchMode->activeToolCmd()).empty() &&
                     st.docMirror.revision() == s.baseline["sketch_revision"],
                     {{"active_tool", st.sketchMode->activeToolCmd()},
                      {"active", st.sketchMode->active()}})) return;
        uxNext(21243, 0); return;
    case 21243:
        if (s.input.key(ImGuiKey_Escape)) uxNext(21244);
        return;
    case 21244: {
        if (st.sketchMode->closing()) return;   // Finish is asynchronous; its replies close the sketch
        if (!uxCheck("sketch_escape_finishes_unedited_sketch", !st.sketchMode->active(),
                     {{"tree", st.docMirror.tree()}})) return;
        const auto built = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Esc profile"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", nlohmann::json::array({
                    {{"id", "e1"}, {"type", "circle"}, {"center", {0, 0}}, {"radius", 4.0},
                     {"construction", false}}})},
                    {"constraints", nlohmann::json::array()}}}}}}}));
        s.secondary = built.id_map.is_object() ? built.id_map.value("$0", std::string()) : "";
        if (!built.aicm_path.empty()) { std::string le; st.loadDocMesh(built.aicm_path, le); }
        if (!uxCheck("sketch_escape_fixture", built.ok && !s.secondary.empty() &&
                     st.sketchMode->enterForFeature(st, s.secondary),
                     {{"error", built.error_message}, {"tree", built.tree}})) return;
        s.baseline["esc_entry"] = st.docMirror.featureContent(s.secondary);
        st.sketchMode->selectEntities({"e1"});
        uxNext(21245, 4); return;
    }
    case 21245:
        if (s.input.key(ImGuiKey_Escape)) uxNext(21246);
        return;
    case 21246: {
        if (!uxCheck("sketch_escape_clears_selection_without_leaving",
                     st.sketchMode->active() && !st.sketchMode->hasEditableSelection(), {})) return;
        st.sketchMode->selectEntities({"e1"});
        s.baseline["esc_revision"] = st.docMirror.revision();
        if (!uxCheck("sketch_escape_edit_fixture",
                     st.sketchMode->onRibbonCommand(st, "sk_construction") &&
                     st.docMirror.revision() != s.baseline["esc_revision"],
                     {{"revision", st.docMirror.revision()}})) return;
        uxNext(21247, 2); return;
    }
    case 21247:
        if (s.input.key(ImGuiKey_Escape)) uxNext(21248);
        return;
    case 21248:
        if (!uxCheck("sketch_escape_after_edit_clears_selection_only",
                     st.sketchMode->active() && !st.sketchMode->hasEditableSelection(), {})) return;
        uxNext(21249, 0); return;
    case 21249:
        if (s.input.key(ImGuiKey_Escape)) uxNext(21250);
        return;
    case 21250:
        if (!uxCheck("sketch_escape_keeps_edited_sketch_open", st.sketchMode->active(),
                     {{"revision", st.docMirror.revision()}})) return;
        // Real Ctrl+Z through the sketcher's own undo path, back to the entry content.
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, true);
        uxNext(21251, 1); return;
    case 21251:
        if (s.input.key(ImGuiKey_Z)) uxNext(21252);
        return;
    case 21252: {
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Ctrl, false);
        if (st.sketchMode->sessionBusy()) return;   // the sketcher's undo is asynchronous
        if (!uxCheck("sketch_escape_undo_restores_entry_content",
                     st.sketchMode->active() &&
                     st.docMirror.featureContent(s.secondary) == s.baseline["esc_entry"],
                     {{"content", st.docMirror.featureContent(s.secondary)},
                      {"entry", s.baseline["esc_entry"]}})) return;
        // An edit to a DIFFERENT feature must not count as a sketch edit.
        const auto other = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Other feature"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", nlohmann::json::array()},
                            {"constraints", nlohmann::json::array()}}}}}}}));
        if (!uxCheck("sketch_escape_other_feature_edit", other.ok, {{"error", other.error_message}}))
            return;
        uxNext(21253, 4); return;
    }
    case 21253:
        if (s.input.key(ImGuiKey_Escape)) uxNext(21254);
        return;
    case 21254:
        if (!uxCheck("sketch_escape_finishes_after_undo_and_other_feature_edit",
                     !st.sketchMode->active(), {{"tree", st.docMirror.tree()}})) return;
        uxNext(213, 8); return;
    case 213:
        if (!uxCheck("enter_actual_3d_sketch", st.sketch3dMode &&
                     st.sketch3dMode->enterNew(st), {{"tree", st.docMirror.tree()}})) return;
        uxNext(2131, 4); return;
    // Esc ladder (3D): armed tool -> disarm only; then (nothing armed/selected, no edits) -> Finish;
    // an edited sketch is never left by Esc.
    case 2131:
        if (!uxCheck("sketch3d_escape_fixture", st.sketch3dMode->onRibbonCommand(st, "sk3d_line"),
                     {})) return;
        uxNext(2132, 2); return;
    case 2132:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2133);
        return;
    case 2133:
        if (!uxCheck("sketch3d_escape_disarms_tool_without_leaving", st.sketch3dMode->active(),
                     {})) return;
        uxNext(2134, 0); return;
    case 2134:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2135);
        return;
    case 2135: {
        if (!uxCheck("sketch3d_escape_finishes_unedited_sketch", !st.sketch3dMode->active(),
                     {{"tree", st.docMirror.tree()}})) return;
        if (!uxCheck("sketch3d_escape_fixture_armed", st.sketch3dMode->enterNew(st) &&
                     st.sketch3dMode->onRibbonCommand(st, "sk3d_point"),
                     {{"tree", st.docMirror.tree()}})) return;
        s.baseline["esc3d_entry"] = st.docMirror.featureContent(st.sketch3dMode->sketchId());
        // A committed edit of the sketch's own content lands while the Point tool is armed (the Esc
        // ladder must still take the tool step first, then refuse to leave an edited sketch).
        const int beforeEdit = st.docMirror.revision();
        nlohmann::json editedParams = {
            {"entities", nlohmann::json::array({
                {{"id", "e1"}, {"type", "point"}, {"p", {1.0, 2.0, 3.0}}}})},
            {"constraints", nlohmann::json::array()}};
        const auto edit = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "edit_feature"}, {"id", st.sketch3dMode->sketchId()}, {"params", editedParams}}}));
        if (!uxCheck("sketch3d_escape_edit_fixture",
                     edit.ok && st.docMirror.revision() != beforeEdit,
                     {{"error", edit.error_message}, {"revision", st.docMirror.revision()}})) return;
        uxNext(2136, 4); return;
    }
    case 2136:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2137);
        return;
    case 2137:
        if (!uxCheck("sketch3d_escape_after_edit_disarms_tool_only", st.sketch3dMode->active(),
                     {{"revision", st.docMirror.revision()}})) return;
        uxNext(2140, 0); return;
    case 2140:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2141);
        return;
    case 2141: {
        if (!uxCheck("sketch3d_escape_keeps_edited_sketch_open", st.sketch3dMode->active(),
                     {{"revision", st.docMirror.revision()}})) return;
        const auto undone = st.docUndo();
        if (!uxCheck("sketch3d_escape_undo_restores_entry_content",
                     undone.ok && st.docMirror.featureContent(st.sketch3dMode->sketchId()) ==
                                      s.baseline["esc3d_entry"],
                     {{"error", undone.error_message}})) return;
        uxNext(2142, 2); return;
    }
    case 2142:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2143);
        return;
    case 2143: {
        if (!uxCheck("sketch3d_escape_finishes_after_undo_to_entry", !st.sketch3dMode->active(),
                     {{"tree", st.docMirror.tree()}})) return;
        if (!uxCheck("sketch3d_escape_other_feature_fixture", st.sketch3dMode->enterNew(st),
                     {{"tree", st.docMirror.tree()}})) return;
        const auto other = st.docMirror.applyOps(st.worker, nlohmann::json::array({
            {{"op", "add_feature"}, {"feature", {{"type", "sketch"}, {"name", "Other feature"},
                {"refs", {{"plane", "plane.top"}}},
                {"params", {{"entities", nlohmann::json::array()},
                            {"constraints", nlohmann::json::array()}}}}}}}));
        if (!uxCheck("sketch3d_escape_other_feature_edit", other.ok,
                     {{"error", other.error_message}})) return;
        uxNext(2144, 4); return;
    }
    case 2144:
        if (s.input.key(ImGuiKey_Escape)) uxNext(2145);
        return;
    case 2145:
        if (!uxCheck("sketch3d_escape_ignores_edits_to_other_features", !st.sketch3dMode->active(),
                     {{"tree", st.docMirror.tree()}})) return;
        if (!uxCheck("sketch3d_escape_restore_active_sketch", st.sketch3dMode->enterNew(st), {})) return;
        uxNext(214, 8); return;
    case 214:
        if (!uxContext(st, "sketch3d", {{"sk3d_line", true}, {"sketch3d_exit", true},
                {"sk3d_fix", false}, {"sk3d_delete", false}, {"sk_line", false}})) return;
        {
            ImVec2 lo, hi;
            if (!uxCheck("sketch3d_viewport_for_shortcut", ui::viewportClearRect(lo, hi), {})) return;
            s.input.point = ImVec2((lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f);
            ImGui::GetIO().AddMousePosEvent(s.input.point.x, s.input.point.y);
        }
        uxNext(215); return;
    case 215:
        if (s.input.key(ImGuiKey_S)) uxNext(2151);
        return;
    case 2151: {
        if (!uxCheckShortcutRendered(st, "shortcut_3d_bar_rendered", 4, "sketch3d_exit"))
            return;
        shoot("shortcut_3d_bar"); uxNext(216, 0); return;
    }
    case 216:
        if (uxClickShortcut(4, "3d")) uxNext(217);
        return;
    case 217: {
        if (!uxCheck("shortcut_3d_finishes_actual_sketch", !st.sketch3dMode->active(),
                     {{"tree", st.docMirror.tree()}, {"items", ui::audit::observedItems()}})) return;
        const bool created = st.docMirror.newAssembly(st.worker, error);
        if (!uxCheck("assembly_fixture", created, {{"error", error}}))
            return;
        st.clearViewportForNewDoc(); st.addDocTab(true);
        st.ribbonTab = AppState::RT_Assembly;
        uxNext(218, 8); return;
    }
    case 218:
        if (!uxContext(st, "assembly", {{"asm_insert", true}, {"asm_mate", true},
                {"sim_new_motion", true}, {"sketch_new", false}})) return;
        shoot("assembly_availability"); uxNext(2182); return;
    case 2182: {
        // A presented mirror starts with the legacy Part tab kind; hydration binds the
        // real assembly snapshot while leaving that enum unchanged.
        const auto snapshot = st.docMirror.snapshot();
        auto& tab = st.docTabs[st.activeTab];
        tab.kind = AppState::DocTab::TabKind::Part;
        tab.aiHandoff = true;
        tab.handoffDocId = tab.docId;
        const bool restored = st.docMirror.restoreSnapshot(snapshot);
        // Exercise the interval before syncActiveTabTitle has updated the cached
        // boolean too: the matching mirror schema is the authoritative kind.
        tab.isAssembly = false;
        if (!uxCheck("presented_assembly_snapshot_hydrated",
                     restored && snapshot.valid() && tab.docId == snapshot.docId &&
                     tab.docId == st.docMirror.docId() && !tab.isAssembly &&
                     st.docMirror.tree().is_object() &&
                     st.docMirror.tree().value("schema", std::string()) == "aicad.asm/1" &&
                     tab.kind == AppState::DocTab::TabKind::Part,
                     {{"snapshot_doc_id", snapshot.docId}, {"snapshot_revision", snapshot.revision},
                      {"tab_doc_id", tab.docId}, {"tab_kind", static_cast<int>(tab.kind)},
                      {"tab_is_assembly", tab.isAssembly}, {"presented_mirror", tab.aiHandoff},
                      {"mirror_doc_id", st.docMirror.docId()}, {"tree", st.docMirror.tree()}}))
            return;
        uxNext(2183, 8); return;
    }
    case 2183: {
        if (!uxContext(st, "presented_assembly_before_title_sync", {{"asm_insert", true}, {"asm_mate", true},
                {"sim_new_motion", true}, {"sketch_new", false}})) return;
        st.syncActiveTabTitle();
        uxNext(21831, 8); return;
    }
    case 21831: {
        if (!uxContext(st, "presented_assembly_snapshot", {{"asm_insert", true}, {"asm_mate", true},
                {"sim_new_motion", true}, {"sketch_new", false}})) return;
        const auto* insert = uxRibbonItem("asm_insert");
        if (!uxCheck("presented_assembly_insert_rendered", insert && insert->value("visible", false),
                     {{"item", insert ? *insert : nlohmann::json()}})) return;
        shoot("presented_assembly_availability"); uxNext(2184); return;
    }
    case 2184:
        if (uxClickItem("asm_insert", "##RibbonBar", [&]() { return uxRibbonItem("asm_insert"); }))
            uxNext(2185);
        return;
    case 2185:
        if (!uxCheck("presented_assembly_insert_opens_real_form",
                     pm()->guestActive() && shotItem("Browse from disk\xe2\x80\xa6", false,
                                                     "FeatureManager"),
                     {{"guest_active", pm()->guestActive()}, {"items", ui::audit::observedItems()}}))
            return;
        shoot("presented_assembly_insert"); uxNext(2186); return;
    case 2186:
        if (clickCancel()) uxNext(2187);
        return;
    case 2187:
        if (st.rpc.busy()) return;   // Cancel reverts a previewed edit asynchronously
        if (!uxCheck("presented_assembly_insert_cancelled", !pm()->active(),
                     {{"mirror_doc_id", st.docMirror.docId()}})) return;
        uxNext(2181); return;
    case 2181:
        st.switchToTab(s.partTab); uxNext(219, 12); return;
    case 219:
        if (st.activeTab != s.partTab || st.rpc.busy()) return;
        if (!uxContext(st, "part_with_background_assembly", {{"asm_insert", false},
                {"sim_new_motion", false}, {"asm_parts_library", true}, {"sketch_new", true}})) return;
        st.makeDrawing();
        uxNext(220, 12); return;
    case 220:
        if (!st.activeTabIsDrawing()) return;
        if (!uxContext(st, "drawing", {{"dwg_note", true}, {"dwg_scale_1_1", false},
                {"asm_insert", false}})) return;
        shoot("drawing_availability"); uxNext(2201); return;
    case 2201:
        st.switchToTab(s.partTab);
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Simulate;
        uxNext(221, 12); return;
    case 221:
        if (st.activeTab != s.partTab || st.rpc.busy()) return;
        if (!uxContext(st, "simulation_no_study", {{"ref_plane", false},
                {"sim_modal_options", false}, {"sim_fatigue_setup", false},
                {"sim_flow_bc", false}, {"sim_new_motion", false}})) return;
        shoot("simulation_availability"); uxNext(2211); return;
    case 2211:
        if (st.rpc.busy()) return;
        if (!uxCheck("modal_study_dispatch_available", st.simManager && st.ribbonDispatch, {})) return;
        st.ribbonDispatch("sim_new_modal");
        uxNext(22111, 0); return;
    case 22111: {
        if (st.rpc.busy()) return;
        const int count = st.simManager ? st.simManager->studyCount() : 0;
        if (!uxCheck("modal_study_fixture", count > 0, {{"count", count}, {"status", st.status}}))
            return;
        st.ribbonTab = 13;  // Static tab; New Study is the fixed picker/shortcut split.
        uxNext(2212, 8); return;
    }
    case 2212: {
        const auto context = ui::commandContext(st);
        if (st.rpc.busy() || context.studyListPending || context.simCreationPending ||
            !context.studyFactsCurrent) return;
        const auto staticChoice = ui::commandAvailability("sim_new_static", context);
        const auto motionChoice = ui::commandAvailability("sim_new_motion", context);
        const auto staticShown = ui::ribbonCommandAvailability("sim_new_static");
        const auto motionShown = ui::ribbonCommandAvailability("sim_new_motion");
        const auto* face = uxRibbonItem("sim_new_picker");
        const auto* caret = uxRibbonDropItem("sim_new_picker");
        if (!uxCheck("study_split_part_variants_have_independent_policy",
                     st.simManager && st.docMirror.docId() == s.part &&
                     staticChoice.visible && staticChoice.enabled &&
                     staticShown.visible && staticShown.enabled &&
                     motionChoice.visible && !motionChoice.enabled && motionChoice.reason &&
                     motionShown.visible && !motionShown.enabled &&
                     face && face->value("visible", false) &&
                     caret && caret->value("visible", false),
                     {{"static_enabled", staticChoice.enabled}, {"motion_enabled", motionChoice.enabled},
                      {"motion_reason", motionChoice.reason ? motionChoice.reason : ""},
                      {"face", face ? *face : nlohmann::json()},
                      {"caret", caret ? *caret : nlohmann::json()}})) return;
        s.baseline = {{"doc_id", st.docMirror.docId()}, {"revision", st.docMirror.revision()},
                      {"tree", st.docMirror.tree()}, {"study_count", st.simManager->studyCount()},
                      {"study_id", st.simManager->activeStudyId()},
                      {"study_definition", st.simManager->activeStudyDefinition()}};
        uxNext(22122, 0); return;
    }
    case 22122:
        if (uxClickOwned("study_split_caret_press_owned", "sim_new_picker_caret", "##RibbonBar",
                         [&]() { return uxRibbonDropItem("sim_new_picker"); })) uxNext(22123);
        return;
    case 22123: {
        const auto* staticRow = uxRibbonPopupRow("sim_new_static", "##fr");
        const nlohmann::json staticItem = staticRow ? *staticRow : nlohmann::json();
        const auto* motionRow = uxRibbonPopupRow("sim_new_motion", "##fr");
        const nlohmann::json motionItem = motionRow ? *motionRow : nlohmann::json();
        const auto motion = ui::commandAvailability("sim_new_motion", ui::commandContext(st));
        if (!uxCheck("study_split_real_variant_rows",
                     staticItem.is_object() && staticItem.value("visible", false) &&
                     motionItem.is_object() && motionItem.value("visible", false) &&
                     motion.visible && !motion.enabled && motion.reason,
                     {{"static", staticItem}, {"motion", motionItem},
                      {"reason", motion.reason ? motion.reason : ""}})) return;
        s.baseline["hover_item"] = motionItem;
        s.baseline["hover_reason"] = motion.reason;
        s.baseline["hover_frames"] = 0;
        uxNext(22124, 0); return;
    }
    case 22124:
        if (uxHoverUnavailable("study_split_disabled_motion_hover_reason")) {
            shoot("study_split_motion_disabled"); uxNext(22125, 0);
        }
        return;
    case 22125:
        if (uxClickOwned("study_split_motion_press_owned", "sim_new_motion_variant", "##Popup_",
                         [&]() { return uxRibbonPopupRow("sim_new_motion", "##fr"); })) uxNext(22126);
        return;
    case 22126: {
        const auto context = ui::commandContext(st);
        if (st.rpc.busy() || context.studyListPending || context.simCreationPending ||
            !context.studyFactsCurrent) return;
        if (!uxCheck("study_split_disabled_motion_no_mutation",
                     uxRibbonPopupRow("sim_new_motion", "##fr") && st.simManager &&
                     st.docMirror.docId() == s.baseline["doc_id"] &&
                     st.docMirror.revision() == s.baseline["revision"] &&
                     st.docMirror.tree() == s.baseline["tree"] &&
                     st.simManager->studyCount() == s.baseline["study_count"] &&
                     st.simManager->activeStudyId() == s.baseline["study_id"] &&
                     st.simManager->activeStudyDefinition() == s.baseline["study_definition"],
                     {{"study_count", st.simManager ? st.simManager->studyCount() : -1},
                      {"study_id", st.simManager ? st.simManager->activeStudyId() : ""},
                      {"revision", st.docMirror.revision()}})) return;
        uxNext(22127, 0); return;
    }
    case 22127:
        if (uxClickOwned("study_split_static_press_owned", "sim_new_static_variant", "##Popup_",
                         [&]() { return uxRibbonPopupRow("sim_new_static", "##fr"); })) uxNext(22121, 0);
        return;
    case 22121: {
        if (st.rpc.busy()) return;
        const int count = st.simManager ? st.simManager->studyCount() : 0;
        const auto definition = st.simManager ? st.simManager->activeStudyDefinition() : nlohmann::json();
        if (!uxCheck("static_study_fixture", count == s.baseline["study_count"].get<int>() + 1 &&
                     definition.is_object() && definition.value("type", std::string()) == "static",
                     {{"count", count}, {"study", definition}, {"status", st.status}}))
            return;
        uxNext(2213, 8); return;
    }
    case 2213:
        if (!uxContext(st, "simulation_existing_modal", {{"sim_modal_options", true},
                {"ref_plane", false}, {"sim_fatigue_setup", false}})) return;
        shoot("simulation_existing_modal"); uxNext(2214); return;
    case 2214:
        st.activeWorkspace = AppState::Workspace::Manufacture;
        st.ribbonTab = AppState::RT_Manufacture;
        uxNext(222, 10); return;
    case 222:
        if (!uxContext(st, "cam_no_job", {{"cam_generate", false}, {"cam_simulate", false},
                {"cam_post", false}, {"cam_op_face", false}})) return;
        shoot("cam_availability"); uxNext(2221); return;
    case 2221:
        st.shotWorkspacePin = -1;
        st.activeWorkspace = AppState::Workspace::Model;
        st.ribbonTab = AppState::RT_SheetMetal;
        uxNext(223, 8); return;
    case 223:
        if (!uxContext(st, "ordinary_part_sheetmetal", {{"sm_flat_pattern", false},
                {"sm_export_flat_dxf", false}, {"sm_base_flange", true}})) return;
        shoot("sheetmetal_availability"); uxNext(2231); return;
    case 2231:
        {
            nlohmann::json result;
            const auto dir = std::filesystem::path(s.dir) /
                ("kicad-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            const bool called = st.worker.call("ecad_new_project",
                {{"dir", dir.string()}, {"name", "UX"}}, result, error, 20000);
            if (!uxCheck("kicad_project_fixture", called && result.is_object() &&
                         !result.contains("code") && result.contains("sch") &&
                         result["sch"].is_object() && result.contains("pcb") && result["pcb"].is_object(),
                         {{"result", result}, {"error", error}})) return;
            s.background["ecad_project"] = result;
            const auto& sch = result["sch"];
            st.addEcadTab("sch", sch.value("doc_id", std::string()),
                          sch.value("revision", 0), "UX.kicad_sch");
            st.docTabs[st.activeTab].path = sch.value("path", std::string());
            st.docTabs[st.activeTab].ecadProjectPath = result.value("project", std::string());
            st.syncEcadProjectFiles(st.docTabs[st.activeTab].ecadProjectPath);
            ui::ecadPrimeActiveApp(st);
            ui::ecadEditorMirror().setDocId(st.ecadDocId);
            ui::ecadEditorLoadResponse(sch);
        }
        st.activeWorkspace = AppState::Workspace::Electronics;
        uxNext(224, 10); return;
    case 224:
        if (!uxContext(st, "schematic", {{"ecad_run_erc", st.ecadKicadStatusKnown &&
                st.ecadKicadStatus.value("found", false)}, {"ecad_run_drc", false},
                {"pcb_update_from_sch", false}})) return;
        shoot("schematic_availability"); uxNext(2241); return;
    case 2241:
        {
            const auto& result = s.background["ecad_project"];
            const auto& pcb = result["pcb"];
            st.addEcadTab("pcb", pcb.value("doc_id", std::string()),
                          pcb.value("revision", 0), "UX.kicad_pcb");
            st.docTabs[st.activeTab].path = pcb.value("path", std::string());
            st.docTabs[st.activeTab].ecadProjectPath = result.value("project", std::string());
            st.syncEcadProjectFiles(st.docTabs[st.activeTab].ecadProjectPath);
            ui::ecadPrimeActiveApp(st);
            ui::ecadEditorMirror().setDocId(st.ecadDocId);
            ui::ecadEditorLoadResponse(pcb);
        }
        uxNext(225, 10); return;
    case 225:
        if (!uxContext(st, "pcb_with_schematic", {{"ecad_run_erc", false},
                {"ecad_run_drc", st.ecadKicadStatusKnown && st.ecadKicadStatus.value("found", false)},
                {"pcb_update_from_sch", true}})) return;
        if (s.regressionCase == "commands") {
            uxRegressionDone("commands", 3000); return;
        }
        shoot("pcb_final"); uxNext(3000, 0); return;
    default:
        properties();
    }
}

}  // namespace scenario_detail
