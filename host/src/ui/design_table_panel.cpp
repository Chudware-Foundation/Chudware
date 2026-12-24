// Design Table panel (SolidWorks "Design Table") — see design_table_panel.h.
//
// An editable grid over the active part/asm document's configurations: rows = configs, columns =
// driven params (+ per-feature suppression). A cell edit writes that config's override via the
// Configurations RPCs (config_set_override / config_set_suppression) through DocMirror::callConfig,
// which ingests the ops-response for the ACTIVE config (so editing the active row updates the
// viewport live) and is a metadata write for inactive rows. Mirrors config_panel's structure,
// registration, and DocMirror usage; the read-only Configurations panel stays unchanged.
#include "design_table_panel.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"

#include "../core/app_state.h"
#include "../core/doc_mirror.h"
#include "../ui_theme.h"
#include "layout.h"             // setNextCommandDialogPlacement (floating dialog anchor)
#include "metrics.h"
#include "widgets/kit.h"
#include "property_manager.h"   // pmFindForm / PMFieldKind / pmFormatDim / pmParseDim
#include "settings_model.h"

namespace ui {

// ---- local JSON helpers (tolerant) ----
static inline std::string djstr(const nlohmann::json& o, const char* k) {
    auto it = o.find(k);
    return (it != o.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

// Extract the numeric value from a param_overrides entry (a bare scalar or a {value, expr} dim
// object). Returns true + fills `out` when a number is present; false for non-numeric / missing.
static bool overrideNumber(const nlohmann::json& v, double& out) {
    if (v.is_number()) { out = v.get<double>(); return true; }
    if (v.is_object()) {
        auto it = v.find("value");
        if (it != v.end() && it->is_number()) { out = it->get<double>(); return true; }
    }
    return false;
}

// A param_overrides entry's typed expression ("=d1*2"), if any (so we display the equation rather
// than the cached value, matching the read-only Configurations panel).
static std::string overrideExpr(const nlohmann::json& v) {
    if (v.is_object()) return djstr(v, "expr");
    return std::string();
}

// The base (un-overridden) value of a feature param from the live tree, formatted for display as a
// faint hint placeholder. The param value in the tree is a number or a {value, expr} dim object.
static std::string baseParamHint(AppState& st, const std::string& featureId,
                                 const std::string& param, bool angle) {
    const nlohmann::json& tree = st.docMirror.tree();
    if (!tree.is_object()) return {};
    auto fa = tree.find("features");
    if (fa == tree.end() || !fa->is_array()) return {};
    for (const auto& f : *fa) {
        if (!f.is_object() || djstr(f, "id") != featureId) continue;
        auto pp = f.find("params");
        if (pp == f.end() || !pp->is_object()) return {};
        auto pv = pp->find(param);
        if (pv == pp->end()) return {};
        double n;
        if (overrideNumber(*pv, n))
            return angle ? (std::to_string((int)n) + "\xc2\xb0") : pmFormatDim(n, st.ips());
        std::string e = overrideExpr(*pv);
        return e;
    }
    return {};
}

// The display name for a feature id from the live tree (its stored "name", or "type·id" fallback,
// matching the FeatureManager's row label). Empty when the feature is gone.
static std::string featureName(AppState& st, const std::string& fid) {
    const nlohmann::json& tree = st.docMirror.tree();
    if (!tree.is_object()) return fid;
    auto fa = tree.find("features");
    if (fa == tree.end() || !fa->is_array()) return fid;
    for (const auto& f : *fa) {
        if (!f.is_object() || djstr(f, "id") != fid) continue;
        std::string nm = djstr(f, "name");
        if (!nm.empty()) return nm;
        std::string ty = djstr(f, "type");
        return ty.empty() ? fid : (ty + "\xc2\xb7" + fid);
    }
    return fid;  // overridden-but-deleted feature: show the raw id so the column is still labelled
}

// True when the active document is a part/asm we can show a design table for (not a drawing tab,
// not the empty start state). Mirrors config_panel::configsApplicable.
static bool dtApplicable(AppState& st) {
    return st.docMirror.hasDoc() && st.workerStarted && !st.activeTabIsDrawing();
}

// ---------------------------------------------------------------------------

const nlohmann::json* DesignTablePanel::detailFor(const std::string& name) const {
    for (const auto& e : detail_)
        if (e.is_object() && djstr(e, "name") == name) return &e;
    return nullptr;
}

void DesignTablePanel::addColumn(const Column& c) {
    for (const auto& e : columns_)
        if (e.suppress == c.suppress && e.featureId == c.featureId && e.param == c.param)
            return;  // already present
    columns_.push_back(c);
}

// Seconds before a failed read is asked for again.
static constexpr double kRetrySeconds = 2.0;

void DesignTablePanel::refresh(AppState& st) {
    if (!dtApplicable(st)) { cacheValid_ = false; return; }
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
            std::string err = r.ok ? djstr(r.result, "message") : r.err;
            if (err.empty()) err = "no reply";
            if (err != lastError_) st.addLog("[design-table] config_list failed: " + err);
            lastError_ = std::move(err);
            // Leave the previous cache in place and ask again after a pause.
            retryAt_ = ImGui::GetTime() + kRetrySeconds;
            return;
        }
        applyList(st, r.result);
        lastError_.clear();
        cacheValid_ = true;
        cacheRevision_ = revision;
    });
}

void DesignTablePanel::applyList(AppState& st, const nlohmann::json& res) {
    names_.clear();
    if (res.contains("configurations") && res["configurations"].is_array())
        for (const auto& n : res["configurations"])
            if (n.is_string()) names_.push_back(n.get<std::string>());
    active_ = djstr(res, "active");
    detail_ = (res.contains("detail") && res["detail"].is_array()) ? res["detail"]
                                                                   : nlohmann::json::array();

    // Seed/merge columns from EVERY (feature_id.param) any config currently overrides, plus a
    // suppression column for every feature any config suppresses. These are always present so the
    // grid round-trips the current config set even before the user adds anything.
    for (const auto& e : detail_) {
        if (!e.is_object()) continue;
        auto ov = e.find("param_overrides");
        if (ov != e.end() && ov->is_object()) {
            for (auto it = ov->begin(); it != ov->end(); ++it) {
                const std::string& k = it.key();  // "fid.param"
                auto dot = k.rfind('.');
                if (dot == std::string::npos) continue;
                Column c;
                c.suppress  = false;
                c.featureId = k.substr(0, dot);
                c.param     = k.substr(dot + 1);
                // Angle detection: ask the PM form whether this param is an angle dim (so we
                // parse/format in degrees). Falls back to length when no form/field is found.
                std::string ty;
                const nlohmann::json& tree = st.docMirror.tree();
                if (tree.is_object())
                    if (auto fa = tree.find("features"); fa != tree.end() && fa->is_array())
                        for (const auto& f : *fa)
                            if (f.is_object() && djstr(f, "id") == c.featureId)
                                { ty = djstr(f, "type"); break; }
                if (const PMFormDef* form = ty.empty() ? nullptr : pmFindForm(ty))
                    for (const auto& fd : form->fields)
                        if (fd.kind == PMFieldKind::Dim && c.param == fd.key)
                            c.angle = (fd.unitLabel && std::strcmp(fd.unitLabel, " [deg]") == 0);
                c.label = featureName(st, c.featureId) + "." + c.param;
                addColumn(c);
            }
        }
        auto sup = e.find("suppressions");
        if (sup != e.end() && sup->is_object()) {
            for (auto it = sup->begin(); it != sup->end(); ++it) {
                if (!(it.value().is_boolean() && it.value().get<bool>())) continue;
                Column c;
                c.suppress  = true;
                c.featureId = it.key();
                c.label     = "Suppress: " + featureName(st, c.featureId);
                addColumn(c);
            }
        }
    }

    // Refresh labels of existing columns (a feature rename should retitle its column).
    for (auto& c : columns_) {
        if (c.suppress) c.label = "Suppress: " + featureName(st, c.featureId);
        else            c.label = featureName(st, c.featureId) + "." + c.param;
    }

    if (selectedRow_ >= (int)names_.size()) selectedRow_ = -1;
}

bool DesignTablePanel::runConfigOp(AppState& st, const std::string& method,
                                   const nlohmann::json& params) {
    core::OpsResponse r = st.docMirror.callConfig(st.worker, method, params);
    if (!r.ok) {
        std::string msg = r.error_message.empty() ? r.error_code : r.error_message;
        st.addLog("[design-table] " + method + " failed: " + msg);
        st.toast(ui::ToastLevel::Error, "Design Table: " + msg);
        invalidate();  // re-pull so the grid reflects the unchanged truth
        return false;
    }
    // The ops-response already refreshed the mirror (tree/revision/owner map) + fired the listener
    // so the FeatureManager repaints. Reload the viewport mesh for the now-active config's geometry
    // (editing the active row changes geometry; an inactive-row edit returns the unchanged mesh).
    if (!r.aicm_path.empty()) {
        std::string le;
        if (!st.loadDocMesh(r.aicm_path, le))
            st.addLog("[design-table] mesh reload failed: " + le);
    }
    invalidate();  // config set changed — re-pull config_list on the next draw
    return true;
}

void DesignTablePanel::buildCandidates(AppState& st, std::vector<Candidate>& out) const {
    out.clear();
    const nlohmann::json& tree = st.docMirror.tree();
    if (!tree.is_object()) return;
    auto fa = tree.find("features");
    if (fa == tree.end() || !fa->is_array()) return;

    // Quick membership test against the current column set.
    auto haveParam = [&](const std::string& fid, const std::string& p) {
        for (const auto& c : columns_)
            if (!c.suppress && c.featureId == fid && c.param == p) return true;
        return false;
    };
    auto haveSuppress = [&](const std::string& fid) {
        for (const auto& c : columns_)
            if (c.suppress && c.featureId == fid) return true;
        return false;
    };

    for (const auto& f : *fa) {
        if (!f.is_object()) continue;
        std::string fid = djstr(f, "id");
        std::string ty  = djstr(f, "type");
        if (fid.empty()) continue;
        std::string fname = featureName(st, fid);

        // Param dims: the same dim fields the PropertyManager form exposes for this feature type.
        if (const PMFormDef* form = ty.empty() ? nullptr : pmFindForm(ty)) {
            for (const auto& fd : form->fields) {
                if (fd.kind != PMFieldKind::Dim) continue;
                if (fd.comingSoon) continue;        // never-serialised discoverability fields
                std::string param = fd.key ? fd.key : "";
                if (param.empty() || haveParam(fid, param)) continue;
                Candidate cand;
                cand.col.suppress  = false;
                cand.col.featureId = fid;
                cand.col.param     = param;
                cand.col.angle     = (fd.unitLabel && std::strcmp(fd.unitLabel, " [deg]") == 0);
                cand.col.label     = fname + "." + param;
                cand.menuLabel     = fname + " / " + (fd.label && *fd.label ? fd.label : param);
                out.push_back(std::move(cand));
            }
        }
        // Suppression candidate (one per feature; sketches/datum reference geometry included — the
        // engine accepts any feature id and the overlay simply skips it when irrelevant).
        if (!haveSuppress(fid)) {
            Candidate cand;
            cand.col.suppress  = true;
            cand.col.featureId = fid;
            cand.col.label     = "Suppress: " + fname;
            cand.menuLabel     = fname + " / [Suppress feature]";
            out.push_back(std::move(cand));
        }
    }
}

void DesignTablePanel::draw(AppState& st) {
    if (!st.showDesignTablePanel) return;
    ui::setNextCommandDialogPlacement("Design Table",
        ImVec2(ui::metrics::px(760), ui::metrics::px(520)),
        ImVec2(ui::metrics::px(340), ui::metrics::px(300)));
    ImGui::SetNextWindowBgAlpha(1.0f);
    if (!kit::toolWindowBegin("Design Table", &st.showDesignTablePanel, ImGuiWindowFlags_NoDocking)) {
        ImGui::End();
        return;
    }
    const auto& pal = ui::palette;
    const ImVec4 accentCol(pal.accent[0], pal.accent[1], pal.accent[2], 1);
    const ImVec4 dimCol(pal.textDim[0], pal.textDim[1], pal.textDim[2], pal.textDim[3]);

    // Gate: only part/asm docs have configurations. Drawing tabs / no-doc show a hint.
    if (!dtApplicable(st)) {
        ui::kit::dimText("Open a part or assembly to edit its design table.");
        cacheValid_ = false;
        addCfgOpen_ = false;
        ImGui::End();
        return;
    }

    // Another document: the previous one's rows and columns go at once, so a fresh doc starts from
    // its own overrides and none of the old grid is shown while its list is read. (Same doc,
    // advancing revision: KEEP the user-added columns.)
    if (cacheDocId_ != st.docMirror.docId()) {
        cacheDocId_ = st.docMirror.docId();
        columns_.clear();
        selectedRow_ = -1;
        applyList(st, nlohmann::json::object());
        lastError_.clear();
        invalidate();
    }
    // Auto-invalidate when the mirror advanced its revision (an edit, undo/redo, a config op done
    // in the Configurations panel): the cached set may be stale.
    if (cacheValid_ && cacheRevision_ != st.docMirror.revision()) cacheValid_ = false;
    if (!cacheValid_) refresh(st);

    // ---- header ----
    ui::kit::sectionHeader("Design Table", nullptr, nullptr, -1, true);
    ImGui::TextWrapped("%d configuration%s, %d driven column%s",
                      (int)names_.size(), names_.size() == 1 ? "" : "s",
                      (int)columns_.size(), columns_.size() == 1 ? "" : "s");


    // ---- toolbar: Add Config / Delete / Activate / Add Column ----
    if (ui::kit::secondaryButton("Add Config...")) {
        addCfgOpen_ = true;
        addCfgName_[0] = 0;
        focusAddCfg_ = true;
    }
    ImGui::SameLine();
    {
        const bool canDelete = selectedRow_ >= 0 && selectedRow_ < (int)names_.size() &&
                               names_.size() > 1;
        if (!canDelete) ImGui::BeginDisabled();
        if (ui::kit::secondaryButton("Delete Config"))
            runConfigOp(st, "config_delete", {{"name", names_[selectedRow_]}});
        if (!canDelete) ImGui::EndDisabled();
        if (ImGui::IsItemHovered() && names_.size() <= 1)
            ImGui::SetTooltip("A document must keep at least one configuration.");
    }
    {
        const bool canActivate = selectedRow_ >= 0 && selectedRow_ < (int)names_.size() &&
                                 names_[selectedRow_] != active_;
        if (!canActivate) ImGui::BeginDisabled();
        if (ui::kit::secondaryButton("Activate"))
            runConfigOp(st, "config_activate", {{"name", names_[selectedRow_]}});
        if (!canActivate) ImGui::EndDisabled();
    }
    ImGui::SameLine();
    if (ui::kit::secondaryButton("Add Column...")) { addOpen_ = true; ImGui::OpenPopup("##addcol"); }

    // ---- add-column popup: candidate dims + suppression entries from the live model ----
    if (ImGui::BeginPopup("##addcol")) {
        std::vector<Candidate> cands;
        buildCandidates(st, cands);
        ImGui::TextColored(dimCol, "Add a column");
        ImGui::Separator();
        if (cands.empty()) {
            ImGui::TextColored(dimCol, "No more columns to add.");
        } else {
            const ImGuiViewport* viewport = ImGui::GetMainViewport();
            const ImVec2 listSize(
                std::min(ui::metrics::px(320), viewport->WorkSize.x * 0.8f),
                std::min(ui::metrics::px(320), viewport->WorkSize.y * 0.5f));
            ImGui::BeginChild("##candlist", listSize, ImGuiChildFlags_None,
                              ImGuiWindowFlags_NoScrollbar);
            for (size_t i = 0; i < cands.size(); ++i) {
                ImGui::PushID((int)i);
                const std::string label = ui::kit::elide(cands[i].menuLabel.c_str(),
                    std::max(1.0f, ImGui::GetContentRegionAvail().x - ui::metrics::px(14)));
                if (ImGui::Selectable(label.c_str())) {
                    addColumn(cands[i].col);
                    ImGui::CloseCurrentPopup();
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", cands[i].menuLabel.c_str());
                ImGui::PopID();
            }
            ui::AdaptiveSurface scrollSurface{};
            scrollSurface.textTertiary = dimCol;
            ui::drawWindowPillScrollbarV(scrollSurface);
            ImGui::EndChild();
        }
        ImGui::EndPopup();
    }

    // ---- add-config inline prompt (mirrors config_panel) ----
    if (addCfgOpen_) {
        ImGui::Separator();
        ImGui::TextColored(dimCol, "New configuration");
        ImGui::SetNextItemWidth(-1);
        if (focusAddCfg_) { ImGui::SetKeyboardFocusHere(); focusAddCfg_ = false; }
        const bool entered = ImGui::InputTextWithHint(
            "##dtcfgname", "name", addCfgName_, sizeof(addCfgName_),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        ImGui::Checkbox("Activate after creating", &addCfgActivate_);
        const bool nameOk = addCfgName_[0] != 0;
        if (!nameOk) ImGui::BeginDisabled();
        const bool create = ImGui::Button("Create") || (entered && nameOk);
        if (!nameOk) ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) addCfgOpen_ = false;
        if (create && nameOk) {
            std::string name(addCfgName_);
            // Seed from the active config so the new row starts as a sibling (SolidWorks behavior).
            nlohmann::json p = {{"name", name}};
            if (!active_.empty()) p["copy_from"] = active_;
            if (runConfigOp(st, "config_add", p)) {
                if (addCfgActivate_) runConfigOp(st, "config_activate", {{"name", name}});
                addCfgOpen_ = false;
            }
        }
    }

    ImGui::Separator();

    if (names_.empty()) {
        ImGui::TextColored(dimCol, "No configurations.");
        ImGui::End();
        return;
    }
    if (columns_.empty()) {
        ui::kit::dimText("No driven columns yet. Use \"Add Column...\" to drive a feature dimension or suppression per configuration.");
        // Still show the config-name list so rows are selectable/activatable.
    }

    // ---- the grid: first column = config name; one column per driven param / suppression ----
    const int ncols = 1 + (int)columns_.size();
    const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                  ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit;
    const float footerHeight = ImGui::GetFrameHeightWithSpacing() + ui::kit::sectionGap();
    const float tableHeight = std::max(ImGui::GetFrameHeightWithSpacing(),
                                      ImGui::GetContentRegionAvail().y - footerHeight);
    if (ImGui::BeginTable("designtable", ncols, flags, ImVec2(0, tableHeight))) {
        ImGui::TableSetupScrollFreeze(ImGui::GetContentRegionAvail().x >= ui::metrics::px(300) ? 1 : 0, 1);
        ImGui::TableSetupColumn("Configuration", ImGuiTableColumnFlags_WidthFixed,
                                160.0f * ui::uiScale);
        for (const auto& c : columns_)
            ImGui::TableSetupColumn(c.label.c_str(), ImGuiTableColumnFlags_WidthFixed,
                                    120.0f * ui::uiScale);
        ui::kit::tableHeaders();

        for (int row = 0; row < (int)names_.size(); ++row) {
            const std::string& name = names_[row];
            const bool isActive = (name == active_);
            const nlohmann::json* d = detailFor(name);
            ImGui::PushID(row);
            ImGui::TableNextRow();

            // Selected-row backing: a translucent accent wash via the table's own row-bg target so
            // it reads over the frost without ImGui's opaque Selectable highlight fighting the glass
            // (rounded pills would clash with the bordered cells; TableSetBgColor honors the grid).
            if (selectedRow_ == row) {
                const ImVec4 sw(pal.selectionHighlight[0], pal.selectionHighlight[1],
                                pal.selectionHighlight[2], pal.selectionHighlight[3]);
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0,
                                       ImGui::ColorConvertFloat4ToU32(sw));
            }

            // --- config-name cell: selectable; double-click activates; active row highlighted ---
            ImGui::TableSetColumnIndex(0);
            std::string nameLabel = (isActive ? std::string("[Active] ") : std::string()) + name;
            if (isActive) ImGui::PushStyleColor(ImGuiCol_Text, accentCol);
            // selected=false: the row backing above (TableSetBgColor) is the selection cue, so the
            // Selectable's own opaque highlight is suppressed to keep the frosted look coherent.
            const bool clicked = ImGui::Selectable(
                nameLabel.c_str(), false,
                ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick);
            if (isActive) ImGui::PopStyleColor();
            if (clicked) {
                selectedRow_ = row;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && !isActive)
                    runConfigOp(st, "config_activate", {{"name", name}});
            }

            // --- driven cells ---
            for (int col = 0; col < (int)columns_.size(); ++col) {
                const Column& c = columns_[col];
                ImGui::TableSetColumnIndex(col + 1);
                ImGui::PushID(col);

                if (c.suppress) {
                    // Suppression checkbox: true when this config explicitly suppresses the feature.
                    bool sup = false;
                    if (d) {
                        auto sIt = d->find("suppressions");
                        if (sIt != d->end() && sIt->is_object()) {
                            auto e = sIt->find(c.featureId);
                            if (e != sIt->end() && e->is_boolean()) sup = e->get<bool>();
                        }
                    }
                    if (ImGui::Checkbox("##sup", &sup))
                        runConfigOp(st, "config_set_suppression",
                                    {{"name", name}, {"feature_id", c.featureId},
                                     {"suppressed", sup}});
                } else {
                    // Numeric param cell: blank = inherits base; an entered value sets the override;
                    // clearing it reverts to base (config_set_override clear:true).
                    char buf[64] = {0};
                    std::string placeholder;  // faint base-value hint when no override
                    if (d) {
                        auto oIt = d->find("param_overrides");
                        if (oIt != d->end() && oIt->is_object()) {
                            auto e = oIt->find(c.key());
                            if (e != oIt->end()) {
                                std::string expr = overrideExpr(*e);
                                double n;
                                std::string disp =
                                    !expr.empty() ? expr
                                    : overrideNumber(*e, n)
                                          ? (c.angle ? (std::to_string((int)n) + "\xc2\xb0")
                                                     : pmFormatDim(n, st.ips()))
                                          : ui::form::inlineText(*e);
                                std::snprintf(buf, sizeof(buf), "%s", disp.c_str());
                            }
                        }
                    }
                    if (buf[0] == 0) {
                        std::string h = baseParamHint(st, c.featureId, c.param, c.angle);
                        placeholder = h.empty() ? "(base)" : (h + "  (base)");
                    }
                    const std::string orig(buf);  // displayed override string before this edit
                    ImGui::SetNextItemWidth(-1);
                    const bool committed = ImGui::InputTextWithHint(
                        "##cell", placeholder.c_str(), buf, sizeof(buf),
                        ImGuiInputTextFlags_EnterReturnsTrue);
                    const bool deactivated = ImGui::IsItemDeactivatedAfterEdit();
                    // Only write when the buffer actually changed: a bare focus-in/out must NOT
                    // re-issue an override (which would push a redundant undo step + rebuild).
                    if ((committed || deactivated) && orig != std::string(buf)) {
                        std::string text(buf);
                        // Trim surrounding whitespace.
                        size_t a = text.find_first_not_of(" \t");
                        size_t b = text.find_last_not_of(" \t");
                        text = (a == std::string::npos) ? std::string()
                                                        : text.substr(a, b - a + 1);
                        if (text.empty()) {
                            // Empty cell => clear the override (revert to base).
                            runConfigOp(st, "config_set_override",
                                        {{"name", name}, {"feature_id", c.featureId},
                                         {"param", c.param}, {"clear", true}});
                        } else if (!text.empty() && text[0] == '=') {
                            // Leading '=' => an expression binding ({value:0, expr}); the engine
                            // re-evaluates it on rebuild. Mirror the PM's expr handling.
                            runConfigOp(st, "config_set_override",
                                        {{"name", name}, {"feature_id", c.featureId},
                                         {"param", c.param},
                                         {"value", {{"value", 0.0}, {"expr", text}}}});
                        } else {
                            double mm = 0.0;
                            std::string perr;
                            const double scale = st.ips() ? 25.4 : 1.0;
                            if (pmParseDim(text, mm, perr, c.angle, scale)) {
                                runConfigOp(st, "config_set_override",
                                            {{"name", name}, {"feature_id", c.featureId},
                                             {"param", c.param}, {"value", mm}});
                            } else {
                                st.toast(ui::ToastLevel::Error,
                                         "Design Table: " + (perr.empty() ? "bad value" : perr));
                                invalidate();  // re-pull to restore the displayed value
                            }
                        }
                    }
                }
                ImGui::PopID();
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::Separator();
    if (ui::kit::secondaryButton("Close")) st.showDesignTablePanel = false;

    ImGui::End();
}

}  // namespace ui
