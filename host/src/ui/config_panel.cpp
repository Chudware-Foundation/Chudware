// Configurations panel (SolidWorks "ConfigurationManager") — see config_panel.h.
//
// Lists the active part/asm document's named configurations and lets the user switch (activate),
// add, and delete them. Per-config param overrides + suppressions are shown READ-ONLY (a later
// design-tables wave adds grid editing). Config ops go through DocMirror::callConfig; a failed op
// toasts and leaves state. config_list is read on the async lane, cached, and read again when the
// mirror's doc id or revision changes, or after any config op.
#include "config_panel.h"

#include <cfloat>
#include <cstdio>
#include <cstring>
#include <string>

#include "imgui.h"

#include "../core/app_state.h"
#include "../core/doc_mirror.h"
#include "../ui_theme.h"   // ui::uiScale
#include "property_manager.h"   // pmFormatDim — match the rest of the UI's dim formatting
#include "settings_model.h"

namespace ui {

// ---- local JSON helpers (tolerant) ----
static inline std::string cjstr(const nlohmann::json& o, const char* k) {
    auto it = o.find(k);
    return (it != o.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

// Format one param_overrides value, which is either a bare scalar or a {value, expr} dim object.
// Lengths route through pmFormatDim so MMGS/IPS display matches the rest of the app; an explicit
// expr (a typed equation) is shown verbatim. Non-numeric scalars (bools/strings) fall back to dump.
static std::string formatOverrideValue(AppState& st, const nlohmann::json& v) {
    if (v.is_object()) {
        std::string expr = cjstr(v, "expr");
        if (!expr.empty()) return expr;
        auto it = v.find("value");
        if (it != v.end() && it->is_number())
            return pmFormatDim(it->get<double>(), st.ips());
        if (it != v.end()) return ui::form::inlineText(*it);
        return ui::form::inlineText(v);
    }
    if (v.is_number()) return pmFormatDim(v.get<double>(), st.ips());
    if (v.is_string()) return v.get<std::string>();
    return ui::form::inlineText(v);
}

// True when the active document is a part/asm we can show configs for (not a drawing tab, not the
// empty start state). Drawing tabs leave the underlying part mirror loaded, so gate on the tab kind.
static bool configsApplicable(AppState& st) {
    return st.docMirror.hasDoc() && st.workerStarted && !st.activeTabIsDrawing();
}

// Seconds before a failed read is asked for again.
static constexpr double kRetrySeconds = 2.0;

// ---------------------------------------------------------------------------

void ConfigPanel::refresh(AppState& st) {
    if (!configsApplicable(st)) { cacheValid_ = false; return; }
    // The engine answers this behind whatever rebuild it is running, so the frame never waits
    // for it: one call at a time, applied when its reply is drained.
    if (fetchInFlight_ || ImGui::GetTime() < retryAt_) return;
    fetchInFlight_ = true;
    const std::string docId = st.docMirror.docId();
    const int revision = st.docMirror.revision();
    const int gen = fetchGen_;
    st.rpc.call("config_list", {{"doc_id", docId}},
                [this, &st, docId, revision, gen](const core::RpcResult& r) {
        fetchInFlight_ = false;
        // The document moved on, or was changed from this panel, while the call was out; the
        // next draw asks again.
        if (gen != fetchGen_ || st.docMirror.docId() != docId ||
            st.docMirror.revision() != revision)
            return;
        if (!r.ok || !r.result.is_object() || r.result.contains("code")) {
            std::string err = r.ok ? cjstr(r.result, "message") : r.err;
            if (err.empty()) err = "no reply";
            if (err != lastError_) st.addLog("[config] config_list failed: " + err);
            lastError_ = std::move(err);
            // Leave the previous cache in place and ask again after a pause.
            retryAt_ = ImGui::GetTime() + kRetrySeconds;
            return;
        }
        applyList(r.result);
        lastError_.clear();
        cacheValid_ = true;
        cacheRevision_ = revision;
    });
}

void ConfigPanel::applyList(const nlohmann::json& res) {
    names_.clear();
    if (res.contains("configurations") && res["configurations"].is_array())
        for (const auto& n : res["configurations"])
            if (n.is_string()) names_.push_back(n.get<std::string>());
    active_ = cjstr(res, "active");
    detail_ = (res.contains("detail") && res["detail"].is_array()) ? res["detail"]
                                                                   : nlohmann::json::array();
    // Keep the expanded-row selection sensible: default to the active config.
    selected_ = -1;
    for (int i = 0; i < (int)names_.size(); ++i)
        if (names_[i] == active_) { selected_ = i; break; }
    if (selected_ < 0 && !names_.empty()) selected_ = 0;
}

bool ConfigPanel::runConfigOp(AppState& st, const std::string& method,
                              const nlohmann::json& params) {
    core::OpsResponse r = st.docMirror.callConfig(st.worker, method, params);
    if (!r.ok) {
        std::string msg = r.error_message.empty() ? r.error_code : r.error_message;
        st.addLog("[config] " + method + " failed: " + msg);
        st.toast(ui::ToastLevel::Error, "Configuration: " + msg);
        invalidate();  // re-pull so the panel reflects the unchanged truth
        return false;
    }
    // The ops-response already refreshed the mirror (tree/revision/owner map) + fired the listener
    // so the FeatureManager repaints. Reload the viewport mesh for the now-active config's geometry.
    if (!r.aicm_path.empty()) {
        std::string le;
        if (!st.loadDocMesh(r.aicm_path, le))
            st.addLog("[config] mesh reload failed: " + le);
    }
    invalidate();  // config set changed — re-pull config_list on the next draw
    return true;
}

void ConfigPanel::drawEmbedded(AppState& st) {
    drawBody(st);
}

void ConfigPanel::drawBody(AppState& st) {
    const auto& pal = ui::palette;
    const ImVec4 accentCol(pal.accent[0], pal.accent[1], pal.accent[2], 1);
    const ImVec4 dimCol(pal.textDim[0], pal.textDim[1], pal.textDim[2], 1);

    // Gate: only part/asm docs have configurations. Drawing tabs / no-doc show a hint.
    if (!configsApplicable(st)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(dimCol, "Open a part or assembly to manage configurations.");
        ImGui::PopTextWrapPos();
        cacheValid_ = false;
        addPromptOpen_ = false;
        return;
    }

    // Another document: nothing of the previous one's list is shown while its own is read.
    if (cacheDocId_ != st.docMirror.docId()) {
        cacheDocId_ = st.docMirror.docId();
        applyList(nlohmann::json::object());
        lastError_.clear();
        invalidate();
    }
    // Auto-invalidate when the mirror advanced its revision (an edit, undo/redo, a config op done
    // elsewhere): the cached name/active/detail set may be stale.
    if (cacheValid_ && cacheRevision_ != st.docMirror.revision()) cacheValid_ = false;
    if (!cacheValid_) refresh(st);

    // ---- header ----
    ImGui::PushFont(st.fonts.medium);
    ImGui::TextColored(accentCol, "Configurations");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::TextColored(dimCol, "(%d)", (int)names_.size());

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(dimCol, "Saved in this document. Select a row to inspect overrides. "
                               "Edit values in Design Table.");
    ImGui::PopTextWrapPos();

    // ---- toolbar: Add / Delete / Activate ----
    if (ImGui::Button("Add...")) {
        addPromptOpen_ = true;
        addNameBuf_[0] = 0;
        focusAddField_ = true;
    }
    ImGui::SameLine();
    {
        // Delete is guarded: never on the last config, and only with a selection.
        const bool canDelete = selected_ >= 0 && selected_ < (int)names_.size() &&
                               names_.size() > 1;
        if (!canDelete) ImGui::BeginDisabled();
        if (ImGui::Button("Delete")) {
            const std::string& name = names_[selected_];
            runConfigOp(st, "config_delete", {{"name", name}});
        }
        if (!canDelete) ImGui::EndDisabled();
        if (ImGui::IsItemHovered() && names_.size() <= 1)
            ImGui::SetTooltip("A document must keep at least one configuration.");
    }
    if (ImGui::GetContentRegionAvail().x > ImGui::CalcTextSize("Add...DeleteActivate").x +
        6 * ImGui::GetStyle().FramePadding.x + 2 * ImGui::GetStyle().ItemSpacing.x)
        ImGui::SameLine();
    {
        const bool canActivate = selected_ >= 0 && selected_ < (int)names_.size() &&
                                 names_[selected_] != active_;
        if (!canActivate) ImGui::BeginDisabled();
        if (ImGui::Button("Activate")) {
            const std::string& name = names_[selected_];
            runConfigOp(st, "config_activate", {{"name", name}});
        }
        if (!canActivate) ImGui::EndDisabled();
    }

    // ---- add-config inline prompt ----
    if (addPromptOpen_) {
        ImGui::Separator();
        ImGui::TextColored(dimCol, "New configuration");
        ImGui::SetNextItemWidth(-1);
        if (focusAddField_) { ImGui::SetKeyboardFocusHere(); focusAddField_ = false; }
        const bool entered = ImGui::InputTextWithHint(
            "##cfgname", "name", addNameBuf_, sizeof(addNameBuf_),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        ImGui::Checkbox("Activate after creating", &addActivate_);
        const bool nameOk = addNameBuf_[0] != 0;
        if (!nameOk) ImGui::BeginDisabled();
        const bool create = ImGui::Button("Create") || (entered && nameOk);
        if (!nameOk) ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) addPromptOpen_ = false;
        if (create && nameOk) {
            std::string name(addNameBuf_);
            // Seed from the active config so the new one starts as a sibling (SolidWorks behavior).
            nlohmann::json p = {{"name", name}};
            if (!active_.empty()) p["copy_from"] = active_;
            if (runConfigOp(st, "config_add", p)) {
                if (addActivate_) runConfigOp(st, "config_activate", {{"name", name}});
                addPromptOpen_ = false;
            }
        }
    }

    ImGui::Separator();

    // ---- configuration list ----
    if (names_.empty()) {
        ImGui::TextColored(dimCol, "%s",
                           cacheValid_ ? "No configurations."
                           : lastError_.empty() ? "Reading configurations\xe2\x80\xa6"
                                                : "The configurations could not be read.");
        return;
    }

    // Frosted-glass card for the config list, matching the PropertyManager form cards so the glass
    // look is consistent across docked panels (text stays legible on glassBg in both themes).
    ImGui::PushStyleColor(ImGuiCol_ChildBg,
        ImVec4(pal.glassBg[0], pal.glassBg[1], pal.glassBg[2], pal.glassBg[3]));
    ImGui::PushStyleColor(ImGuiCol_Border,
        ImVec4(pal.glassBorder[0], pal.glassBorder[1], pal.glassBorder[2], pal.glassBorder[3]));
    // Grow with the list (including expanded overrides) until eight lines, then scroll.
    const float cap = 8.0f * ImGui::GetTextLineHeightWithSpacing() + 2 * ImGui::GetStyle().WindowPadding.y;
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, cap));
    ImGui::BeginChild("cfglist", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    for (int i = 0; i < (int)names_.size(); ++i) {
        const std::string& name = names_[i];
        const bool isActive = (name == active_);
        ImGui::PushID(i);

        // Prefix the active row so its status survives clipping a long name.
        const std::string label = isActive ? "Active  |  " + name : name;
        if (isActive) ImGui::PushStyleColor(ImGuiCol_Text, accentCol);
        const bool clicked = ImGui::Selectable(label.c_str(), selected_ == i,
                                               ImGuiSelectableFlags_AllowDoubleClick);
        if (isActive) ImGui::PopStyleColor();
        if (clicked) {
            selected_ = i;
            // Double-click activates (SolidWorks: double-click a config to switch to it).
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !isActive)
                runConfigOp(st, "config_activate", {{"name", name}});
        }
        if (ImGui::IsItemHovered() && ImGui::CalcTextSize(label.c_str()).x > ImGui::GetItemRectSize().x)
            ImGui::SetTooltip("%s", label.c_str());

        // Per-config overrides + suppressions, READ-ONLY, shown under the SELECTED row only (keeps
        // the list compact; the active/selected config's deltas are what the user is reasoning about).
        if (selected_ == i) {
            const nlohmann::json* d = nullptr;
            for (const auto& e : detail_)
                if (e.is_object() && cjstr(e, "name") == name) { d = &e; break; }
            ImGui::Indent(16.0f * ui::uiScale);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(dimCol, "Selected: %s", name.c_str());
            int shown = 0;
            if (d) {
                auto ovIt = d->find("param_overrides");
                if (ovIt != d->end() && ovIt->is_object()) {
                    for (auto it = ovIt->begin(); it != ovIt->end(); ++it) {
                        // key is "fid.param"; value is a scalar or {value,expr}.
                        std::string disp = formatOverrideValue(st, it.value());
                        ImGui::TextColored(dimCol, "%s = %s", it.key().c_str(), disp.c_str());
                        ++shown;
                    }
                }
                auto supIt = d->find("suppressions");
                if (supIt != d->end() && supIt->is_object()) {
                    for (auto it = supIt->begin(); it != supIt->end(); ++it) {
                        if (it.value().is_boolean() && it.value().get<bool>()) {
                            ImGui::TextColored(dimCol, "%s: suppressed", it.key().c_str());
                            ++shown;
                        }
                    }
                }
            }
            if (shown == 0)
                ImGui::TextColored(dimCol, "No overrides");
            ImGui::PopTextWrapPos();
            ImGui::Unindent(16.0f * ui::uiScale);
        }
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);

}

}  // namespace ui
