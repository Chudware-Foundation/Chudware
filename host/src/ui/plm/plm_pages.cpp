// PLM Project Hub — page bodies.
//
// Files (items grid + track/link) and
// Team & Sync (remotes, one-button sync, advisory locks) are implemented
// here. Every page reads only the cached rows on g_plmHub (filled by
// plm_state.cpp) and mutates via async st.rpc; on a successful mutation it bumps
// the generation so caches refetch.
#include "plm_hub.h"
#include "plm_ui.h"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "imgui.h"

#include "core/app_state.h"
#include "core/async_rpc.h"
#include "plm_workspace.h"
#include "ui/file_dialog.h"
#include "ui/icons.h"
#include "ui/metrics.h"
#include "ui/widgets/kit.h"
#include "ui_theme.h"
#include "util/managed_tools.h"
#include "util/time_local.h"

namespace ui {
namespace {

nlohmann::json pathParam(AppState& st) {
    nlohmann::json p;
    p["path"] = st.plmProjectPath();
    return p;
}

// A self-bounding "card": ui::kit::cardBegin IS this idiom — the wave-0 kit absorbed the
// AutoResizeY child, the deferred background draw-channel and the glassCardWash + tint gradient
// from right here. What stays local is what the kit has no parameter for: the SELECTED ring
// (ui::glassSelectionGlow, the app's one selected look) and the click-anywhere-in-the-card hit
// test plmCardEnd reports back for row selection.
static std::vector<bool> s_cardSel;

void plmCardBegin(const char* id, bool sel, float padX = 8.0f, float padY = 6.0f,
                  const float* tint = nullptr, float tintA = 0.20f) {
    // The pads the call sites pass are a density HINT, not free geometry: 3-5dp is the dense
    // activity/commit rhythm (Compact), 6dp the task/issue/release card rhythm (Cozy). From there
    // the padding, corner and wash are the kit's. tintA has no kit equivalent — the shared card
    // wash is one strength app-wide, and the tint HUE is what carries the priority/severity.
    ui::kit::pushDensity(padY <= 5.0f ? ui::kit::Density::Compact : ui::kit::Density::Cozy);
    (void)padX;
    (void)tintA;
    ui::kit::cardBegin(id, /*title=*/nullptr, /*icon=*/nullptr, /*open=*/nullptr,
                       sel ? palette.accent : tint);
    s_cardSel.push_back(sel);
}

// Close a card opened with plmCardBegin. Returns true if the card body was clicked outside any
// inner widget (for row/card selection).
bool plmCardEnd(float gap = 3.0f) {
    const bool sel = !s_cardSel.empty() && s_cardSel.back();
    if (!s_cardSel.empty()) s_cardSel.pop_back();

    // Hit test and rect must both be read while the card's child window is still current.
    const bool clicked = ImGui::IsWindowHovered() &&
                         ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                         !ImGui::IsAnyItemHovered();
    if (sel) {
        // Drawn on the CONTENT channel so it lands above the wash cardEnd paints behind it; the
        // rings step inward from the edge, well outside the card's content padding.
        const ImVec2 mn = ImGui::GetWindowPos();
        const ImVec2 sz = ImGui::GetWindowSize();
        ui::glassSelectionGlow(ImGui::GetWindowDrawList(), mn,
                               ImVec2(mn.x + sz.x, mn.y + sz.y),
                               ui::kit::rowRound() / ui::uiScale, palette.accent);
    }
    ui::kit::cardEnd();
    ui::kit::popDensity();
    ImGui::Dummy(ImVec2(0, gap * ui::uiScale));
    return clicked;
}

// Dim helper text. Wraps to the content-region width so long paragraphs never
// run off the right edge (short inline uses after SameLine wrap harmlessly).
void dimText(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    ImGui::PushStyleColor(ImGuiCol_Text,
        ImVec4(palette.textDim[0], palette.textDim[1], palette.textDim[2], 1.0f));
    ImGui::TextWrappedV(fmt, ap);
    ImGui::PopStyleColor();
    va_end(ap);
}

// (ISO timestamp shortening lives in plm_state.cpp as ui::plmNiceTime — the
// quickbar's presence tooltip spells lock expiry the same way this TU does.)

// Read-only text the user can select and copy (Ctrl-C / right-click). Styled to
// look like a plain label — transparent frame, no padding, full-width — but it's
// a real text field so highlighting and copy/paste work throughout the hub.
void plmCopyText(const char* id, const std::string& text, const float* col = nullptr) {
    const float* c = col ? col : palette.text;
    const float S = ui::uiScale;
    char buf[1024]; std::snprintf(buf, sizeof(buf), "%s", text.c_str());
    // A read-only field that reads like a plain label: a barely-there frame (so the
    // eye sees text, not a box) but real horizontal padding so the glyphs never jam
    // against the left edge, and vertical padding so the row has proper height. The
    // faint hover/active wash is the only affordance that it's selectable.
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered,
        ImVec4(palette.text[0], palette.text[1], palette.text[2], 0.05f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive,
        ImVec4(palette.text[0], palette.text[1], palette.text[2], 0.07f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(c[0], c[1], c[2], 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6 * S, 2 * S));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5 * S);
    ImGui::SetNextItemWidth(-1);
    ImGui::InputText(id, buf, sizeof(buf), ImGuiInputTextFlags_ReadOnly);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(4);
}

// A wrapping item title/message. Every list card uses this so long text wraps to
// the card width (and grows the AutoResizeY card) instead of clipping — unlike
// plmCopyText, which is a single-line field. Plain text, so a click on it counts
// as a card-body click (used to select the row and reveal its admin controls).
// `col` = text colour (nullptr = default). Pass alignFrame when it shares a line
// with a framed widget (e.g. a severity badge) so baselines line up.
void plmItemTitle(const std::string& text, const float* col = nullptr,
                  bool alignFrame = false) {
    const float* c = col ? col : palette.text;
    if (alignFrame) ImGui::AlignTextToFramePadding();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(c[0], c[1], c[2], 1.0f));
    ImGui::TextUnformatted(text.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
}

// Tight, uniform metrics for a card's admin action row — shown only when the card
// is selected. Every card's controls use these so spacing/padding read identically.
void plmActionRowBegin() {
    const float S = ui::uiScale;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4 * S, 1 * S));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(3 * S, 1 * S));
}
void plmActionRowEnd() { ImGui::PopStyleVar(2); }

}  // namespace

// ---- the one glass action button (declared in plm_hub.h) ----------------------
//
// Deliberately NOT a forward to ui::kit::secondaryButton: that is a themed
// ImGui::Button — flat fill, no atlas icon slot, no frosted base. This is the glass
// language the ribbon and the Parts hub use, and the hub's action rows are built on
// it. What it no longer owns is its own geometry: padding, corner radius and the icon
// tier all come from the kit / metrics, so it tracks the app rhythm.
//
// The Graph tab used to carry a byte-copy of this with padX 12dp instead of 13dp,
// which is why its buttons were a pixel narrower per side than every other page's.
// One definition, published, ends that.
namespace {
constexpr float kGlassAccentIdleA  = 0.66f;
constexpr float kGlassAccentHovA   = 0.80f;
constexpr float kGlassAccentHeldA  = 0.92f;
constexpr float kGlassGhostHovA    = 0.06f;
constexpr float kGlassGhostHeldA   = 0.10f;
constexpr float kGlassBorderA      = 0.55f;   // matches ui::kit's chip/button hairline
}  // namespace

bool plmGlassButton(const char* id, const char* label, const char* icon, bool accent,
                    float widthOverride) {
    const float iconSz  = (icon && icon[0]) ? ui::metrics::U(4.0f) : 0.0f;
    const float iconGap = iconSz > 0.0f ? ui::metrics::U(1.5f) : 0.0f;
    const float padX    = kit::padX();
    const float textW   = (label && label[0]) ? ImGui::CalcTextSize(label).x : 0.0f;
    const float content = iconSz + iconGap + textW;
    const float w = widthOverride > 0.0f ? widthOverride : (padX * 2.0f + content);
    const float h = ImGui::GetFrameHeight();   // aligns with adjacent input rows

    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 p1(p0.x + w, p0.y + h);
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(w, h));
    const bool hov = ImGui::IsItemHovered(), held = ImGui::IsItemActive();
    ImDrawList* dl = ImGui::GetWindowDrawList();

    // Flat button face + hairline border, the same shadowless surface ui::kit's
    // buttons use. (ui::glassBackground is a PANEL surface — its offset drop shadow
    // made every PLM button look heavier than the rest of the app's controls.)
    const float rndPx = kit::rowRound();
    dl->AddRectFilled(p0, p1, Palette::toU32(palette.button), rndPx);

    ImVec4 fill(palette.accent[0], palette.accent[1], palette.accent[2],
                held ? kGlassAccentHeldA : hov ? kGlassAccentHovA : kGlassAccentIdleA);
    if (accent) {
        dl->AddRectFilled(p0, p1, ImGui::GetColorU32(fill), rndPx);
    } else if (hov) {
        dl->AddRectFilled(p0, p1, ImGui::GetColorU32(ImVec4(
            palette.text[0], palette.text[1], palette.text[2],
            held ? kGlassGhostHeldA : kGlassGhostHovA)), rndPx);
    }
    float edge[4];
    Palette::withAlpha(accent ? palette.accent : palette.border, edge, kGlassBorderA);
    dl->AddRect(p0, p1, Palette::toU32(edge), rndPx, 0, ui::metrics::stroke(1.0f));

    // On the accent wash the ink is derived from that fill, not assumed white — the
    // light theme's accent is bright enough that white text vanishes on it.
    const ImU32 tcol = accent ? ImGui::GetColorU32(ui::maxContrastTextOn(fill))
                              : Palette::toU32(palette.text);
    float x = p0.x + (w - content) * 0.5f;
    if (iconSz > 0.0f) {
        ui::drawIconGlass(dl, icon, ImVec2(x + iconSz * 0.5f, p0.y + h * 0.5f), iconSz,
                          tcol, 0);
        x += iconSz + iconGap;
    }
    if (textW > 0.0f)
        dl->AddText(ImVec2(x, p0.y + (h - ImGui::GetTextLineHeight()) * 0.5f), tcol, label);
    return clicked;
}

// ---- Files --------------------------------------------------------------------

namespace {

struct KindFilter { const char* label; const char* match; };  // match "" = all
static const KindFilter kFilters[] = {
    {"All", ""}, {"Design", "design"}, {"Documents", "docs"}, {"Code", "code"},
};

bool passesFilter(const PlmItemRow& it, int f) {
    if (f == 0) return true;
    if (f == 1) return it.kind == "part" || it.kind == "assembly" ||
                       it.kind == "drawing" || it.kind == "ecad" || it.kind == "cam";
    if (f == 2) return it.kind == "requirements" ||
                       (it.kind == "deliverable" && it.docType != "software" &&
                        it.docType != "linked_repo");
    if (f == 3) return it.docType == "software" || it.docType == "linked_repo";
    return true;
}

void doTrack(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy || !H.trackPath[0]) return;
    H.busy = true; H.actionErr.clear();
    nlohmann::json p = pathParam(st);
    p["file_path"] = H.trackPath;
    st.rpc.call("plm_item_add", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        if (!plmOk(r, H.actionErr)) { st.toast(ui::ToastLevel::Error, H.actionErr); return; }
        H.trackPath[0] = '\0';
        st.toast(ui::ToastLevel::Success, "Tracking new file");
        plmInvalidate();
    });
}

void doLink(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy || !H.linkUrl[0]) return;
    H.busy = true; H.actionErr.clear();
    nlohmann::json p = pathParam(st);
    p["url"] = H.linkUrl;
    p["name"] = H.linkName[0] ? H.linkName : "Linked repo";
    if (H.linkCheckout[0]) p["checkout_path"] = H.linkCheckout;  // local clone for pinning
    st.rpc.call("plm_link_repo", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        if (!plmOk(r, H.actionErr)) { st.toast(ui::ToastLevel::Error, H.actionErr); return; }
        H.linkUrl[0] = '\0'; H.linkName[0] = '\0'; H.linkCheckout[0] = '\0';
        st.toast(ui::ToastLevel::Success, "Linked GitHub repo");
        plmInvalidate();
    });
}

// Take an absolute path and store it in `dst`, made relative to the project folder
// (plm_item_add expects a project-relative path). A pick outside the project is
// rejected with a toast. Empty `abs` (dialog cancelled) is a silent no-op.
void storeProjectRelative(AppState& st, std::string abs, char* dst, size_t dstSz) {
    if (abs.empty()) return;
    std::string root = st.plmProjectPath();
    for (char& c : abs)  if (c == '\\') c = '/';
    for (char& c : root) if (c == '\\') c = '/';
    if (!root.empty() && root.back() == '/') root.pop_back();
    if (abs.size() > root.size() + 1 &&
        abs.compare(0, root.size(), root) == 0 && abs[root.size()] == '/') {
        std::snprintf(dst, dstSz, "%s", abs.c_str() + root.size() + 1);
    } else {
        st.toast(ui::ToastLevel::Error, "Pick a file or folder inside the project");
    }
}

void browseTrackFile(AppState& st) {
    storeProjectRelative(st, ui::openFileDialog(
        "All files (*.*)\0*.*\0Documents (*.pdf *.docx *.xlsx)\0*.pdf;*.docx;*.xlsx\0"),
        g_plmHub.trackPath, sizeof(g_plmHub.trackPath));
}

void browseTrackFolder(AppState& st) {
    storeProjectRelative(st, ui::openFolderDialog(),
                         g_plmHub.trackPath, sizeof(g_plmHub.trackPath));
}

// The linked-repo checkout is an arbitrary local folder (not project-relative) —
// store it verbatim.
void browseCheckoutFolder(AppState&) {
    std::string abs = ui::openFolderDialog();
    if (!abs.empty())
        std::snprintf(g_plmHub.linkCheckout, sizeof(g_plmHub.linkCheckout), "%s", abs.c_str());
}

void doUntrack(AppState& st, const std::string& itemId) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true;
    nlohmann::json p = pathParam(st);
    p["item_id"] = itemId;
    st.rpc.call("plm_item_untrack", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
        st.toast(ui::ToastLevel::Info, "Stopped tracking");
        plmInvalidate();
    });
}


// The where-used explorer: a cached band under the Files list answering "who uses
// this item?" with the DIRECT consumers plm_where_used derives from the project's
// own documents — nothing inferred, no invented relationships. Rows are drillable
// (ask the same question of a consumer) and openable when they carry a real path.
void drawWhereUsedExplorer(AppState& st, float bandH) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsureWhereUsed(st);

    // Selected item's display title (fall back to the raw id if its row is gone).
    std::string title = H.wuTarget;
    for (const auto& it : H.items)
        if (it.itemId == H.wuTarget) { title = it.path; break; }

    ui::pushGlassChildStyle(9.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10 * S, 8 * S));
    ImGui::BeginChild("##wu_panel", ImVec2(0, bandH), ImGuiChildFlags_Borders);
    ImGui::PopStyleVar();

    plmSectionHeader("Where used", "mesh");
    ImGui::SameLine();
    ImGui::AlignTextToFramePadding();
    dimText("%s", title.c_str());
    const float closeW = 52 * S;
    ImGui::SameLine(ImGui::GetContentRegionMax().x - closeW);
    const bool close = ImGui::SmallButton("Close");
    ImGui::Separator();

    if (H.wuLoading && (H.wuFor != H.wuTarget || H.wuRows.empty())) {
        plmSpinner("Finding consumers");
    } else if (!H.wuErr.empty()) {
        plmError(H.wuErr);
    } else if (H.wuRows.empty()) {
        (void)ui::kit::emptyState("mesh", "Not used anywhere else",
            "No assembly, drawing or CAM job in this project references it.");
    } else {
        ImGui::BeginChild("##wu_rows", ImVec2(0, 0), ImGuiChildFlags_None);
        for (const auto& c : H.wuRows) {
            ImGui::PushID(c.itemId.c_str());
            plmCardBegin("##wu_row", false, 8.0f, 4.0f, palette.accent, 0.12f);
            plmDocTypeTag("", c.kind);
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextWrapped("%s", !c.path.empty() ? c.path.c_str()
                                                     : c.itemId.c_str());
            ImGui::SameLine();
            char via[32];
            if (c.via == "source")
                std::snprintf(via, sizeof(via), "source");
            else if (c.count > 1)
                std::snprintf(via, sizeof(via), "component x%d", c.count);
            else
                std::snprintf(via, sizeof(via), "component");
            ui::kit::chip(via, ui::kit::Tone::Neutral);
            if (!c.partNumber.empty()) dimText("%s", c.partNumber.c_str());
            plmActionRowBegin();
            if (ImGui::SmallButton("Where used")) {   // drill one level upward
                H.wuTarget = c.itemId;
                H.wuErr.clear();
            }
            if (!c.path.empty()) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Open")) {
                    std::string abs = st.plmProjectPath();
                    if (!abs.empty() && abs.back() != '/' && abs.back() != '\\')
                        abs += '/';
                    abs += c.path;
                    for (char& ch : abs) if (ch == '\\') ch = '/';
                    st.requestOpenPath = abs;
                }
            }
            plmActionRowEnd();
            plmCardEnd();
            ImGui::PopID();
        }
        ImGui::EndChild();
    }
    ImGui::EndChild();
    ui::popGlassChildStyle();
    if (close) H.wuTarget.clear();
}
}  // namespace

void drawFilesTab(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsureItems(st);

    dimText("Choose a file to open it, view its history or see where it is used.");
    if (kit::secondaryButton("Add file...")) browseTrackFile(st);
    ImGui::SameLine();
    if (kit::secondaryButton("Add folder...")) browseTrackFolder(st);
    if (H.trackPath[0]) {
        ImGui::TextWrapped("%s", H.trackPath);
        if (kit::primaryButton("Start tracking", !H.busy)) doTrack(st);
        ImGui::SameLine();
        if (kit::secondaryButton("Cancel")) H.trackPath[0] = '\0';
    }
    if (ui::kit::disclosure("Link a code repository")) {
        dimText("Track issues from a Git repository. Its code stays under separate version control.");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##linkurl", "https://github.com/owner/repo",
                                 H.linkUrl, sizeof(H.linkUrl));
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##linkname", "Display name (optional)",
                                 H.linkName, sizeof(H.linkName));
        if (kit::secondaryButton("Choose local copy...")) browseCheckoutFolder(st);
        if (H.linkCheckout[0]) dimText("%s", H.linkCheckout);
        if (kit::primaryButton("Link repository", H.linkUrl[0] && !H.busy)) doLink(st);
    }
    plmError(H.actionErr);

    // filter pills + sort dropdown
    ImGui::Dummy(ImVec2(0, 6 * S));
    for (int i = 0; i < (int)(sizeof(kFilters) / sizeof(kFilters[0])); ++i) {
        if (i) ImGui::SameLine();
        bool sel = (H.kindFilter == i);
        ImGui::PushStyleColor(ImGuiCol_Button, sel
            ? ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.30f)
            : ImVec4(palette.button[0], palette.button[1], palette.button[2], 0.5f));
        if (ImGui::SmallButton(kFilters[i].label)) H.kindFilter = i;
        ImGui::PopStyleColor();
    }
    // Sort control, pinned to the right of the filter row.
    static const char* kSort[] = {
        "Name (A-Z)", "Type", "Revision", "Status", "Changed first",
    };
    ui::kit::fieldEnum("##sort", "Sort", &H.sortMode, kSort, IM_ARRAYSIZE(kSort),
                      ui::kit::FieldOpts().withEnumStyle(ui::kit::EnumStyle::Combo));
    ImGui::Separator();
    ImGui::Spacing();

    // Only the item list scrolls; the header + track/link + filter row above stay
    // pinned at the top of the panel. An open where-used explorer takes a band at
    // the bottom; the list gives up that height.
    const float wuBandH = !H.wuTarget.empty()
        ? std::max(150.0f * S, ImGui::GetContentRegionAvail().y * 0.38f) : 0.0f;
    auto endList = [&]() {
        ImGui::EndChild();
        if (wuBandH > 0.0f) drawWhereUsedExplorer(st, wuBandH);
    };
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##files_list",
                      ImVec2(0, wuBandH > 0.0f ? -(wuBandH + 6 * S) : 0.0f),
                      ImGuiChildFlags_None);
    ImGui::PopStyleVar();
    if (H.itemsLoading && H.items.empty()) { plmSpinner("Loading"); endList(); return; }
    if (!H.itemsErr.empty()) { plmError(H.itemsErr); endList(); return; }

    // Rebuild only when rows or controls change, not on every rendered frame.
    if (H.filesViewRevision != H.itemsRevision ||
        H.filesViewFilter != H.kindFilter || H.filesViewSort != H.sortMode) {
        auto& view = H.filesView;
        view.clear();
        view.reserve(H.items.size());
        for (size_t i = 0; i < H.items.size(); ++i)
            if (passesFilter(H.items[i], H.kindFilter)) view.push_back(i);
        std::stable_sort(view.begin(), view.end(), [&](size_t ai, size_t bi) {
            const auto& a = H.items[ai];
            const auto& b = H.items[bi];
            switch (H.sortMode) {
                case 1: return a.kind + a.docType < b.kind + b.docType;
                case 2: {  // revision, highest first
                    const std::string& ra = !a.rev.empty() ? a.rev : a.workingRev;
                    const std::string& rb = !b.rev.empty() ? b.rev : b.workingRev;
                    return ra > rb;
                }
                case 3: return a.lifecycle < b.lifecycle;
                case 4: return a.dirty > b.dirty;
                default: return a.path < b.path;
            }
        });
        H.filesViewRevision = H.itemsRevision;
        H.filesViewFilter = H.kindFilter;
        H.filesViewSort = H.sortMode;
    }

    int shown = 0;
    for (size_t index : H.filesView) {
        const auto& it = H.items[index];
        ++shown;
        ImGui::PushID(it.itemId.c_str());
        bool sel = (H.selectedItem == it.itemId);
        const float* ftint = it.dirty ? palette.statusWarn
                           : (it.lifecycle == "Released" ? palette.statusOk : palette.accent);
        plmCardBegin("##fitem", sel, 8.0f, 4.0f, ftint, 0.13f);

        // one padded row: [TAG] path .......... rev · lifecycle  ●
        // The badge is measured (same text plmLifecycleBadge prints) and pinned right; the
        // path is elided to the space left of it so a long path never runs under the badge.
        const std::string& badgeRev = !it.rev.empty() ? it.rev : it.workingRev;
        const std::string badgeText =
            badgeRev.empty() ? it.lifecycle : badgeRev + " \xc2\xb7 " + it.lifecycle;
        const float dotW = it.dirty ? ImGui::GetStyle().ItemSpacing.x + 8.0f * S : 0.0f;
        const float badgeW = ImGui::CalcTextSize(badgeText.c_str()).x + dotW;
        const float badgeGap = 12.0f * S;
        plmDocTypeTag(it.docType, it.kind);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        const float pathX = ImGui::GetCursorPosX();
        const float rightX = ImGui::GetContentRegionMax().x;
        const float pinX = rightX - badgeW;
        // Below a readable path width the badge drops to its own line instead.
        const bool badgeInline = pinX - badgeGap - pathX >= 96.0f * S;
        const float pathMaxW = badgeInline ? pinX - badgeGap - pathX : rightX - pathX;
        const std::string pathShown = ui::kit::elide(it.path.c_str(), pathMaxW);
        ImGui::TextUnformatted(pathShown.c_str());
        if (pathShown != it.path) ui::kit::itemTooltip(it.path.c_str());

        if (badgeInline) ImGui::SameLine(pinX);
        plmLifecycleBadge(it.lifecycle, badgeRev);
        if (it.dirty) {
            // filled dot via the draw-list — the ● glyph isn't in the font atlas.
            ImGui::SameLine();
            const float r = 4.0f * S;
            ImVec2 o = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(r * 2, ImGui::GetTextLineHeight()));
            ImGui::GetWindowDrawList()->AddCircleFilled(
                ImVec2(o.x + r, o.y + ImGui::GetTextLineHeight() * 0.5f), r,
                ImGui::GetColorU32(ImVec4(palette.statusWarn[0], palette.statusWarn[1],
                                          palette.statusWarn[2], 1.0f)), 16);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Changes since the last recorded version");
        }

        if (sel) {
            ImGui::Spacing();
            dimText("%s  \xc2\xb7  %s%s", it.kind.c_str(),
                    it.docType.empty() ? "design document" : it.docType.c_str(),
                    it.partNumber.empty() ? "" : ("  \xc2\xb7  " + it.partNumber).c_str());
            if (ImGui::SmallButton("Where used")) {
                H.wuTarget = it.itemId;   // opens the cached explorer band below
                H.wuErr.clear();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Open")) {
                std::string abs = st.plmProjectPath();
                if (!abs.empty() && abs.back() != '/' && abs.back() != '\\')
                    abs += '/';
                abs += it.path;
                for (char& c : abs) if (c == '\\') c = '/';
                st.requestOpenPath = abs;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("View history")) {
                H.histItemFilter = it.itemId;
                H.histAuthorFilter.clear();
                H.histScope = H.histActor = 0;
                H.histGen = -1;
                H.selectedEntry.clear();
                H.page = PlmPage::History;
            }
            if (plmConfirmAction("untrack", "Stop tracking...",
                "Stop recording changes to this file? The file stays on disk.", "Stop tracking"))
                doUntrack(st, it.itemId);
        }
        if (plmCardEnd()) H.selectedItem = sel ? "" : it.itemId;
        ImGui::PopID();
    }
    if (shown == 0)
        plmEmptyState("(#)", "No files here yet",
                      "Choose Add file or Add folder to start tracking.");
    endList();
}

void plmDrawFilesPage(AppState& st) {
    plmCopyText("##project_path", st.plmProjectPath(), palette.textDim);
    drawFilesTab(st);
}

// ---- History ------------------------------------------------------------------

void plmDrawHistoryPage(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsureHistory(st);
    plmEnsureItems(st);   // the item filter draws its choices from the Files rows


    dimText("Select a version to restore the whole project. Filters only change what appears in this list.");
    static const char* kScope[] = {"Design", "Planning", "All"};
    if (ui::kit::segmented("##hist_scope", kScope, 3, &H.histScope))
        H.histGen = -1;
    // Live filters: item narrows the fetch itself (plm_history filters by item_id
    // server-side); person and AI-vs-human apply to the cached rows. Every choice
    // is derived from cached rows — nothing invented.
    if (H.histActor || !H.histItemFilter.empty() || !H.histAuthorFilter.empty()) {
        if (kit::secondaryButton("Clear filters")) {
            H.histActor = 0;
            H.histItemFilter.clear();
            H.histAuthorFilter.clear();
            H.histGen = -1;
        }
        for (const auto& it : H.items)
            if (it.itemId == H.histItemFilter) dimText("Showing changes to %s", it.path.c_str());
    }
    if (ui::kit::disclosure("Filter by file or author")) {
        static unsigned long long itemRevision = ~0ULL, authorRevision = ~0ULL;
        static std::vector<std::string> itemNames, authorNames;
        if (itemRevision != H.itemsRevision) {
            itemRevision = H.itemsRevision;
            itemNames.assign(1, "All items");
            itemNames.reserve(H.items.size() + 1);
            for (const auto& item : H.items) itemNames.push_back(item.path);
        }
        int selectedItem = 0;
        for (size_t i = 0; i < H.items.size(); ++i)
            if (H.items[i].itemId == H.histItemFilter) { selectedItem = (int)i + 1; break; }
        if (ui::kit::fieldCombo("##hist_item", "Item", &selectedItem, itemNames)) {
            H.histItemFilter = selectedItem > 0 ? H.items[(size_t)selectedItem - 1].itemId : "";
            H.histGen = -1;
        }
        if (authorRevision != H.historyRevision) {
            authorRevision = H.historyRevision;
            std::set<std::string> authors;
            for (const auto& entry : H.history)
                if (!entry.author.empty()) authors.insert(entry.author);
            authorNames.assign(1, "Anyone");
            authorNames.insert(authorNames.end(), authors.begin(), authors.end());
        }
        const auto author = std::find(authorNames.begin() + 1, authorNames.end(), H.histAuthorFilter);
        int selectedAuthor = author == authorNames.end() ? 0 : (int)(author - authorNames.begin());
        if (ui::kit::fieldCombo("##hist_author", "Author", &selectedAuthor, authorNames))
            H.histAuthorFilter = selectedAuthor > 0 ? authorNames[(size_t)selectedAuthor] : "";
        static const char* kActor[] = {"All", "People", "AI"};
        const float actorW = 3.0f * (ImGui::CalcTextSize("People").x + 2.0f * ui::kit::padX());
        (void)ui::kit::segmented("##hist_actor", kActor, 3, &H.histActor, actorW);
    }
    ImGui::Separator();
    ImGui::Spacing();

    // Header + scope toggle stay pinned; the timeline scrolls below.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##hist_scroll", ImVec2(0, 0), ImGuiChildFlags_None);
    ImGui::PopStyleVar();
    if (!H.histErr.empty()) { plmError(H.histErr); ImGui::EndChild(); return; }
    if (H.histLoading || H.histGen == -1) { plmSpinner("Loading"); ImGui::EndChild(); return; }
    if (H.history.empty()) {
        plmEmptyState("[~]", "No history yet", "Save a checkpoint to start tracking.");
        ImGui::EndChild();
        return;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float lineX = ImGui::GetCursorScreenPos().x + 9 * S;
    ImU32 lineCol = ImGui::ColorConvertFloat4ToU32(
        ImVec4(palette.border[0], palette.border[1], palette.border[2], palette.border[3]));
    float prevY = -1.0f;
    // client-side row filters (person, AI-vs-human) over the cached fetch
    auto passes = [&](const PlmEntryRow& e) {
        if (!H.histAuthorFilter.empty() && e.author != H.histAuthorFilter)
            return false;
        if (H.histActor == 1 && e.authorKind == "ai") return false;
        if (H.histActor == 2 && e.authorKind != "ai") return false;
        return true;
    };
    size_t matched = 0;
    static std::set<std::string> expandedNoChangeRuns;
    auto noChange = [](const PlmEntryRow& entry) {
        return entry.scope != "planning" && entry.kind != "release" &&
            entry.summary == "No design changes." &&
            (entry.message.empty() || entry.message == entry.summary);
    };
    size_t expandedUntil = 0;
    for (size_t index = 0; index < H.history.size(); ++index) {
        const auto& e = H.history[index];
        if (!passes(e)) continue;
        if (index >= expandedUntil && noChange(e)) {
            size_t end = index + 1;
            while (end < H.history.size() && noChange(H.history[end]) &&
                   passes(H.history[end])) ++end;
            if (end - index > 1) {
                const std::string key = st.plmProjectPath() + ":" + e.commit;
                const bool open = expandedNoChangeRuns.count(key) != 0;
                ImGui::PushID(e.commit.c_str());
                const std::string label = (open ? "Hide " : "Show ") +
                    std::to_string(end - index) + " checkpoints · No design changes";
                if (ui::kit::secondaryButton(label.c_str())) {
                    if (open) expandedNoChangeRuns.erase(key);
                    else expandedNoChangeRuns.insert(key);
                }
                ImGui::PopID();
                if (!open) {
                    matched += end - index;
                    index = end - 1;
                    continue;
                }
                expandedUntil = end;
            }
        }
        ++matched;
        ImGui::PushID(e.commit.c_str());
        bool sel = (H.selectedEntry == e.commit);
        bool rel = (e.kind == "release");

        ImGui::Indent(26 * S);
        float cardTop = ImGui::GetCursorScreenPos().y;
        const float* htint = rel ? palette.statusOk
                           : (e.scope == "planning" ? palette.statusWarn : palette.accent);
        plmCardBegin("##hrow", sel, 8.0f, 4.0f, htint, 0.13f);
        if (rel) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImVec4(palette.statusOk[0], palette.statusOk[1], palette.statusOk[2], 1.0f));
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("[Release]");
            ImGui::PopStyleColor();
            ImGui::SameLine();
        }
        else if (e.kind == "auto") {
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImVec4(palette.textDim[0], palette.textDim[1], palette.textDim[2], 0.85f));
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("save");
            ImGui::PopStyleColor();
            ImGui::SameLine();
        }
        std::string headline = !e.message.empty() ? e.message
                             : (!e.summary.empty() ? e.summary : "(saved)");
        plmItemTitle(headline, nullptr, /*alignFrame=*/rel || e.kind == "auto");
        dimText("%s  \xc2\xb7  %s", e.author.c_str(), plmNiceTime(e.authoredAt).c_str());
        if (sel) {
            ImGui::PushStyleColor(ImGuiCol_Button,
                ImVec4(palette.button[0], palette.button[1], palette.button[2], 0.8f));
            if (plmConfirmAction(e.commit.c_str(), "Restore project...",
                    "Replace the working files for the entire project with this version? "
                    "Save a checkpoint first to keep your current changes. Earlier history stays available.",
                    "Restore project")) {
                H.busy = true;
                nlohmann::json p = pathParam(st);
                p["commit"] = e.commit;
                st.rpc.call("plm_restore", p, [&st](const core::RpcResult& r) {
                    g_plmHub.busy = false;
                    std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
                    st.toast(ui::ToastLevel::Success, "Restored — saved as the latest version");
                    plmInvalidate();
                });
            }
            ImGui::PopStyleColor();
        }
        bool clicked = plmCardEnd();
        ImGui::Unindent(26 * S);

        // timeline node + connector, centred on the card we just drew. plmCardEnd
        // appends a 4px gap Dummy, so the card bottom is the cursor minus that gap.
        float cardBot = ImGui::GetCursorScreenPos().y - 4 * S;
        float midY = (cardTop + cardBot) * 0.5f;
        if (prevY >= 0) dl->AddLine(ImVec2(lineX, prevY), ImVec2(lineX, midY), lineCol, 2 * S);
        ImU32 dotCol = ImGui::ColorConvertFloat4ToU32(rel
            ? ImVec4(palette.statusOk[0], palette.statusOk[1], palette.statusOk[2], 1.0f)
            : ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.85f));
        dl->AddCircleFilled(ImVec2(lineX, midY), 5 * S, dotCol);
        prevY = midY;

        if (clicked) H.selectedEntry = sel ? "" : e.commit;
        ImGui::PopID();
    }
    if (matched == 0)
        plmEmptyState("history", "No matching entries",
                      "Nothing in this scope matches the item, person and AI "
                      "filters. Loosen a filter to see more history.");
    ImGui::EndChild();
}

// ---- Releases -----------------------------------------------------------------

namespace {
static std::string s_releaseItem;   // item whose release form is open
static char        s_releaseNote[256] = {};

void doRelease(AppState& st, const std::string& itemId, bool confirm) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true; H.actionErr.clear();
    nlohmann::json p = pathParam(st);
    p["item_id"] = itemId;
    p["message"] = s_releaseNote;
    p["confirm"] = confirm;
    st.rpc.call("plm_release", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        if (!plmOk(r, H.actionErr)) return;
        std::string rev = r.result.value("rev", "");
        st.toast(ui::ToastLevel::Success, "Released revision " + rev);
        s_releaseItem.clear(); s_releaseNote[0] = '\0';
        plmInvalidate();
    });
}
}  // namespace


void plmDrawReleasesPage(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsureItems(st);

    dimText("Release a design to freeze its current revision. Earlier revisions stay in History.");
    ImGui::Spacing();

    // Header stays pinned; the lifecycle board scrolls below.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##rel_scroll", ImVec2(0, 0), ImGuiChildFlags_None);
    ImGui::PopStyleVar();
    if (!H.itemsErr.empty()) { plmError(H.itemsErr); ImGui::EndChild(); return; }
    if (H.itemsLoading && H.items.empty()) {
        plmSpinner("Loading");
        ImGui::EndChild();
        return;
    }
    if (H.items.empty()) {
        plmEmptyState("(#)", "Nothing to release yet",
                      "Add a design or document, then release it here.");
        ImGui::EndChild();
        return;
    }

    // The lifecycle board: In work / Released / Superseded. Buckets come straight
    // from each item's lifecycle; anything not yet released is in work.
    struct Lane {
        const char* title; const char* hint; const float* tint;
        std::vector<const PlmItemRow*> rows;
    };
    Lane lanes[3] = {
        {"In progress", "Nothing waiting — everything here is released.",
         palette.accent, {}},
        {"Released", "No released revisions yet.", palette.statusOk, {}},
        {"Replaced", "No revision has been replaced yet.", palette.textDim, {}},
    };
    for (const auto& it : H.items) {
        if (it.lifecycle == "Released")        lanes[1].rows.push_back(&it);
        else if (it.lifecycle == "Superseded") lanes[2].rows.push_back(&it);
        else                                   lanes[0].rows.push_back(&it);
    }

    // One card per item; the in-work lane carries the inline release form (note +
    // plain-language failure + confirm override) — the SAME doRelease path as
    // before, never a second implementation of release logic.
    auto drawCard = [&](const PlmItemRow& it, int lane) {
        ImGui::PushID(it.itemId.c_str());
        const bool open = (s_releaseItem == it.itemId);
        plmCardBegin("##rel", open, 8.0f, 6.0f, lanes[lane].tint, 0.13f);
        plmDocTypeTag(it.docType, it.kind);
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        plmItemTitle(it.path, nullptr, /*alignFrame=*/true);
        plmLifecycleBadge(it.lifecycle, !it.rev.empty() ? it.rev : it.workingRev);
        if (lane == 0) {
            ImGui::SameLine(0, 12 * S);
            if (ui::kit::secondaryButton(open ? "Cancel" : "Release…")) {
                s_releaseItem = open ? "" : it.itemId;
                s_releaseNote[0] = '\0';
                H.actionErr.clear();
            }
            if (open) {
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6 * S, 4 * S));
                ImGui::SetNextItemWidth(-1);
                ImGui::InputTextWithHint("##relnote",
                                         "What is ready in this revision?",
                                         s_releaseNote, sizeof(s_releaseNote));
                ImGui::PopStyleVar();
                if (kit::primaryButton("Freeze revision", !H.busy))
                    doRelease(st, it.itemId, false);
                if (!H.actionErr.empty()) {
                    plmError(H.actionErr);
                    if (plmConfirmAction("override", "Review override...",
                            "Release this revision despite the warning above? "
                            "Check that all required files and changes are included.", "Release anyway"))
                        doRelease(st, it.itemId, true);
                }
                if (H.busy) plmSpinner("Releasing");
            }
        }
        plmCardEnd();
        ImGui::PopID();
    };
    auto drawLane = [&](int lane, bool first) {
        ui::kit::sectionHeader(lanes[lane].title, nullptr, nullptr,
                               (int)lanes[lane].rows.size(), first);
        if (lanes[lane].rows.empty()) dimText("%s", lanes[lane].hint);
        for (const PlmItemRow* it : lanes[lane].rows) drawCard(*it, lane);
    };

    // Three columns when the pane is wide enough; stacked lanes when it is not
    const bool wide = ImGui::GetContentRegionAvail().x >= ui::metrics::px(850.0f);
    if (wide && ImGui::BeginTable("##rel_board", 3,
                                  ImGuiTableFlags_SizingStretchSame |
                                  ImGuiTableFlags_NoPadOuterX)) {
        ImGui::TableNextRow();
        for (int lane = 0; lane < 3; ++lane) {
            ImGui::TableSetColumnIndex(lane);
            drawLane(lane, true);
        }
        ImGui::EndTable();
    } else {
        for (int lane = 0; lane < 3; ++lane) drawLane(lane, lane == 0);
    }

    ImGui::EndChild();
}

// ---- Team & Sync --------------------------------------------------------------

namespace {

// Kind → user-facing label. SSH/HTTPS name the protocol the user picked in the
// share dialog — that is a deliberate choice, not leaked tool vocabulary.
const char* teamKindLabel(const std::string& kind) {
    if (kind == "folder")     return "Shared folder";
    if (kind == "ssh")        return "Server (SSH)";
    if (kind == "https")      return "Server (HTTPS)";
    if (kind == "plm-server") return "Live server";
    return "Shared location";
}

const char* teamKindIcon(const std::string& kind) {
    if (kind == "folder")     return "body_folder";
    if (kind == "plm-server") return "team";
    return "vendor_globe";
}

// Share-this-project dialog lifetime. Opening prefills the display name from the
// OS user; closing from the async add-remote callback is deferred one frame
// because CloseCurrentPopup only works inside the popup's own scope.
bool s_shareOpen  = false;
bool s_shareClose = false;

void openShareDialog() {
    auto& H = g_plmHub;
    H.actionErr.clear();
    if (!H.shareDisplay[0]) {
        const char* u = std::getenv("USER");
        if (!u || !u[0]) u = std::getenv("USERNAME");
        if (u && u[0]) std::snprintf(H.shareDisplay, sizeof(H.shareDisplay), "%s", u);
    }
    s_shareOpen = true;
}

// One-button sync against one shared location (contract §6.3–§6.4). The outcome
// is stored per remote and reported in plain language. A same-design collision
// never raises a prompt: the service already preserved BOTH versions as a copy
// (§6.4) and the UI only reports that it happened.
void doTeamSync(AppState& st, const std::string& remoteId) {
    auto& H = g_plmHub;
    if (!H.syncingRemote.empty()) return;
    H.syncingRemote = remoteId;
    if (H.lastSyncRemote == remoteId) { H.lastSyncMsg.clear(); H.lastSyncCopies.clear(); }
    nlohmann::json p = pathParam(st);
    p["remote_id"] = remoteId;
    st.rpc.call("plm_sync", p, [&st, remoteId](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.syncingRemote.clear();
        H.lastSyncRemote = remoteId;
        H.lastSyncCopies.clear();
        std::string hint;
        if (!plmOk(r, hint)) {
            H.lastSyncOk = false;
            H.lastSyncMsg = plmTeamFriendlyError(plmReason(r), hint);
            st.toast(ui::ToastLevel::Error, H.lastSyncMsg);
            return;
        }
        const bool pulled = r.result.value("pulled", false);
        const bool pushed = r.result.value("pushed", false);
        if (auto c = r.result.find("conflicts_copied"); c != r.result.end() && c->is_array())
            for (const auto& e : *c) {
                if (!e.is_object()) continue;
                std::string n = e.value("name", std::string());
                if (n.empty()) n = e.value("path", std::string());
                if (n.empty()) n = e.value("new_item_id", std::string());
                if (!n.empty()) H.lastSyncCopies.push_back(std::move(n));
            }
        H.lastSyncOk = true;
        if (pulled && pushed)
            H.lastSyncMsg = "Brought in the team's changes and published yours.";
        else if (pulled) H.lastSyncMsg = "Brought in the team's changes.";
        else if (pushed) H.lastSyncMsg = "Published your changes.";
        else             H.lastSyncMsg = "Already up to date.";
        if (!H.lastSyncCopies.empty()) {
            char extra[96];
            std::snprintf(extra, sizeof(extra),
                          " %d design%s edited on both sides — both versions were kept.",
                          (int)H.lastSyncCopies.size(),
                          H.lastSyncCopies.size() == 1 ? " was" : "s were");
            H.lastSyncMsg += extra;
        }
        st.toast(ui::ToastLevel::Success, H.lastSyncMsg);
        plmInvalidate();   // a pull may have rewritten items/history — refetch all
    });
}

// The service keeps a location's name as a plain identifier and refuses spaces, so "Team
// folder" is stored as "Team-folder" and read back with its spaces.
std::string storedPlaceName(const std::string& typed) {
    std::string out;
    for (unsigned char c : typed) {
        if (std::isalnum(c)) out += (char)c;
        else if (!out.empty() && out.back() != '-') out += '-';
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

std::string shownPlaceName(std::string name) {
    std::replace(name.begin(), name.end(), '-', ' ');
    return name;
}

void doAddRemote(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy || !H.shareLocation[0]) return;
    H.busy = true; H.actionErr.clear();
    static const char* kKinds[] = {"folder", "ssh", "https"};
    const int k = std::clamp(H.shareKind, 0, 2);
    nlohmann::json p = pathParam(st);
    p["kind"] = kKinds[k];
    p["url"]  = H.shareLocation;
    std::string name = storedPlaceName(H.shareName);
    if (name.empty()) name = k == 0 ? "Team-folder" : "Team-server";
    p["name"] = name;
    if (H.shareDisplay[0]) p["display_name"] = H.shareDisplay;
    st.rpc.call("plm_add_remote", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        std::string hint;
        if (!plmOk(r, hint)) {
            H.actionErr = plmTeamFriendlyError(plmReason(r), hint);
            return;
        }
        H.actionErr.clear();
        H.shareLocation[0] = '\0';
        H.shareName[0] = '\0';
        s_shareClose = true;
        st.toast(ui::ToastLevel::Success,
                 "Connected — press Sync now to share and receive changes");
        plmInvalidate();
    });
}

// Release one of MY advisory locks from the Team page (the quickbar owns
// acquire/override for the active document).
void doTeamUnlock(AppState& st, const std::string& itemId) {
    auto& H = g_plmHub;
    const PlmRemoteRow* rm = plmTeamLockRemote();
    if (H.busy || !rm) return;
    H.busy = true;
    nlohmann::json p = pathParam(st);
    p["item_id"] = itemId;
    p["remote_id"] = rm->id;
    st.rpc.call("plm_unlock", p, [&st](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string hint;
        if (!plmOk(r, hint)) {
            st.toast(ui::ToastLevel::Error, plmTeamFriendlyError(plmReason(r), hint));
            return;
        }
        st.toast(ui::ToastLevel::Info, "Editing lock released");
        plmInvalidate();
    });
}

// The three places a project can be shared, in the words someone choosing between them needs.
struct ShareWay { const char* title; const char* icon; const char* what; const char* need; };
constexpr ShareWay kShareWays[] = {
    {"Shared folder", "body_folder",
     "A folder everyone on the team can open, such as an office network drive.",
     "Simplest. Nothing to set up."},
    {"Your own server", "vendor_globe",
     "A computer the team signs in to over SSH.",
     "You need its address and a login."},
    {"Web address", "team",
     "A project hosted on a server that is reached over HTTPS.",
     "You need the project's link."},
};

void drawShareProjectDialog(AppState& st) {
    auto& H = g_plmHub;
    if (s_shareOpen) {
        ImGui::OpenPopup("Share this project##plm_share");
        s_shareOpen = false;   // consume: the popup now owns its lifetime
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(metrics::px(460), 0));
    if (!ImGui::BeginPopupModal("Share this project##plm_share", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize))
        return;
    const auto label = [](const char* text) {
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        kit::dimText(text);
    };
    const char* ways[] = {kShareWays[0].title, kShareWays[1].title, kShareWays[2].title};
    H.shareKind = std::clamp(H.shareKind, 0, 2);
    kit::segmented("##kind", ways, 3, &H.shareKind, ImGui::GetContentRegionAvail().x);
    kit::dimText(kShareWays[H.shareKind].what);

    if (H.shareKind == 0) {
        label("Which folder?");
        const char* browse = "Browse...";
        const float bw = ImGui::CalcTextSize(browse).x + kit::padX() * 2.0f + metrics::px(4);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - bw -
                                ImGui::GetStyle().ItemSpacing.x);
        ImGui::InputTextWithHint("##share_loc", "A folder everyone can reach",
                                 H.shareLocation, sizeof(H.shareLocation));
        ImGui::SameLine();
        if (kit::secondaryButton(browse, true, nullptr, ImVec2(bw, 0))) {
            std::string abs = ui::openFolderDialog();
            if (!abs.empty())
                std::snprintf(H.shareLocation, sizeof(H.shareLocation), "%s", abs.c_str());
        }
    } else {
        label("What is its address?");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##share_loc",
            H.shareKind == 1 ? "user@host:projects/gearbox" : "https://host/projects/gearbox",
            H.shareLocation, sizeof(H.shareLocation));
    }
    label("Your name, as the team will see it");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##share_disp", "Your name", H.shareDisplay, sizeof(H.shareDisplay));
    label("What to call this place (optional)");
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##share_name", H.shareKind == 0 ? "Team folder" : "Team server",
                             H.shareName, sizeof(H.shareName));

    kit::inlineStatus(H.actionErr.c_str(), kit::Tone::Err);
    kit::gapSection();
    if (H.busy) {
        plmSpinner("Connecting");
    } else {
        if (kit::primaryButton("Connect", H.shareLocation[0] != '\0',
                               "Choose a folder or enter an address first"))
            doAddRemote(st);
        ImGui::SameLine();
        if (kit::secondaryButton("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            H.actionErr.clear();
            ImGui::CloseCurrentPopup();
        }
    }
    if (s_shareClose) { s_shareClose = false; ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
}

bool shareWayCard(int i, float w, float h) {
    const ShareWay& way = kShareWays[i];
    ImGui::PushID(i);
    const ImVec2 mn = ImGui::GetCursorScreenPos(), mx(mn.x + w, mn.y + h);
    const bool clicked = ImGui::InvisibleButton("##way", ImVec2(w, h));
    const bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float round = metrics::rounding(10), pad = metrics::px(16), r = metrics::px(20);
    dl->AddRectFilled(mn, mx, Palette::toU32(palette.panelBg), round);
    if (hovered) dl->AddRectFilled(mn, mx, kit::toneU32(kit::Tone::Accent, 0.06f), round);
    dl->AddRect(mn, mx, hovered ? Palette::toU32(palette.accent) : controlBorderU32(), round, 0,
                metrics::stroke(1.0f));
    const ImVec2 c(mn.x + pad + r, mn.y + pad + r);
    dl->AddCircleFilled(c, r, kit::toneU32(kit::Tone::Accent, 0.14f));
    plmDrawIcon(dl, way.icon, c, metrics::px(20), Palette::toU32(palette.accent));
    const float tw = w - pad * 2.0f;
    float y = c.y + r + metrics::px(12);
    plmTextAt(dl, g_plmHub.titleFont, ImVec2(mn.x + pad, y), Palette::toU32(palette.text),
              way.title, tw);
    y += ImGui::GetTextLineHeight() + metrics::px(8);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(mn.x + pad, y),
                Palette::toU32(palette.text), way.what, nullptr, tw);
    y += ImGui::CalcTextSize(way.what, nullptr, false, tw).y + metrics::px(8);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(mn.x + pad, y),
                Palette::toU32(palette.textDim), way.need, nullptr, tw);
    ImGui::PopID();
    return clicked;
}

void drawNotShared() {
    ImGui::PushFont(g_plmHub.titleFont);
    ImGui::TextUnformatted("Only you have this project");
    ImGui::PopFont();
    kit::dimText("Share it to work on it with other people. Everyone keeps a full copy on their own "
                 "computer, and Sync passes the changes around. Where should the team meet?");
    ImGui::Dummy(ImVec2(0, metrics::px(8)));
    const float gap = metrics::px(12), space = ImGui::GetContentRegionAvail().x;
    const int across = space >= metrics::px(600) ? 3 : 1;
    const float w = (space - gap * (across - 1)) / across;
    // Cards in a row share the height of the wordiest one.
    float text = 0.0f;
    const float tw = w - metrics::px(32);
    for (const auto& way : kShareWays)
        text = std::max(text, ImGui::CalcTextSize(way.what, nullptr, false, tw).y +
                                  ImGui::CalcTextSize(way.need, nullptr, false, tw).y);
    const float h = metrics::px(16 + 40 + 12 + 8 + 8 + 16) + ImGui::GetTextLineHeight() + text;
    for (int i = 0; i < 3; ++i) {
        if (i % across) ImGui::SameLine(0, gap);
        if (shareWayCard(i, w, h)) { g_plmHub.shareKind = i; openShareDialog(); }
    }
}

// "parts/Gripper.step+" -> "Gripper"; the raw id when the row is gone.
std::string teamItemName(const std::string& itemId) {
    for (const auto& it : g_plmHub.items)
        if (it.itemId == itemId && !it.path.empty()) return plmItemName(it.path);
    return itemId;
}

// Someone and what they are doing, with an optional button at the right end.
bool personRow(const std::string& who, const std::string& avatar, const std::string& sub,
               const char* chip, kit::Tone tone, const char* button) {
    const float line = ImGui::GetTextLineHeight(), h = line * 2.0f + metrics::px(14);
    const float w = ImGui::GetContentRegionAvail().x, r = metrics::px(15);
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    ImGui::Dummy(ImVec2(w, h));
    const ImVec2 after = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    plmDrawAvatar(dl, avatar, ImVec2(mn.x + r, mn.y + h * 0.5f), r);
    float right = mn.x + w;
    bool hit = false;
    if (button) {
        const float bw = ImGui::CalcTextSize(button).x + kit::padX() * 2.0f;
        right -= bw;
        ImGui::SetCursorScreenPos(ImVec2(right, mn.y + (h - ImGui::GetFrameHeight()) * 0.5f));
        hit = kit::secondaryButton(button, !g_plmHub.busy, nullptr, ImVec2(bw, 0));
        ImGui::SetCursorScreenPos(after);
        right -= metrics::px(10);
    }
    if (chip) {
        const float cw = ImGui::CalcTextSize(chip).x + metrics::px(14);
        const ImVec2 a(right - cw, mn.y + (h - line) * 0.5f - metrics::px(1));
        dl->AddRectFilled(a, ImVec2(right, a.y + line + metrics::px(2)), kit::toneU32(tone, 0.16f),
                          kit::chipRound());
        dl->AddText(ImVec2(a.x + metrics::px(7), a.y + metrics::px(1)), kit::toneU32(tone), chip);
        right -= cw + metrics::px(10);
    }
    const float tx = mn.x + r * 2.0f + metrics::px(10);
    plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(6)), Palette::toU32(palette.text), who,
              right - tx);
    plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(8) + line),
              Palette::toU32(palette.textDim), sub, right - tx);
    return hit;
}

// The live session, on a server that orders every edit itself: nothing to sync, no locks.
void drawLiveSession(AppState& st, const PlmRemoteRow& rm) {
    auto& L = g_plmHub.live;
    if (L.joined && L.remoteId == rm.id) {
        kit::chip(L.connected ? "Editing live" : "Reconnecting",
                  L.connected ? kit::Tone::Ok : kit::Tone::Warn, /*dot=*/true,
                  L.connected ? "This computer is in a live editing session."
                              : "The connection dropped. Your edits resume once it is back.");
        ImGui::SameLine();
        ImGui::TextUnformatted(teamItemName(L.itemId).c_str());
        for (const auto& peer : L.peers)
            personRow(peer.display, peer.display, "Here now", nullptr, kit::Tone::Neutral, nullptr);
        if (L.peers.empty()) kit::dimText("Nobody else has joined yet.");
        if (L.leaving) kit::spinner("Leaving");
        else if (kit::secondaryButton("Leave live editing")) plmLiveLeave(st);
    } else if (L.joining && L.remoteId == rm.id) {
        kit::spinner("Joining live session");
    } else {
        kit::dimText("Here everyone edits the same design at the same time. Open one, then choose "
                     "Join live editing from the revision badge in its feature tree.");
    }
    if (!L.err.empty() && L.remoteId == rm.id) kit::inlineStatus(L.err.c_str(), kit::Tone::Err);
}

// One shared location: what it is, how the last sync went, and the Sync button.
void drawRemoteCard(AppState& st, const PlmRemoteRow& rm) {
    auto& H = g_plmHub;
    ImGui::PushID(rm.id.c_str());
    plmBoxBegin("##remote", nullptr);
    const float r = metrics::px(20), line = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(p.x + r, p.y + r), r, kit::toneU32(kit::Tone::Accent, 0.14f));
    plmDrawIcon(dl, teamKindIcon(rm.kind), ImVec2(p.x + r, p.y + r), metrics::px(20),
                Palette::toU32(palette.accent));

    const bool syncing = H.syncingRemote == rm.id, idle = H.syncingRemote.empty();
    const char* label = syncing ? "Syncing" : "Sync now";
    const float bw = rm.canLive ? 0.0f
        : ImGui::CalcTextSize("Sync now").x + kit::padX() * 2.0f + metrics::px(16);
    const float tx = p.x + r * 2.0f + metrics::px(12), tw = p.x + w - bw - metrics::px(12) - tx;
    plmTextAt(dl, H.titleFont, ImVec2(tx, p.y), Palette::toU32(palette.text),
              shownPlaceName(rm.name), tw);
    const std::string where = std::string(teamKindLabel(rm.kind)) +
                              (rm.url.empty() ? std::string() : ", " + rm.url);
    const bool cut = plmTextAt(dl, nullptr, ImVec2(tx, p.y + line + metrics::px(5)),
                               Palette::toU32(palette.textDim), where, tw);
    ImGui::InvisibleButton("##where", ImVec2(w - bw - metrics::px(12), r * 2.0f));
    if (!rm.url.empty()) {
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s%sRight-click to copy the location.", cut ? rm.url.c_str() : "",
                              cut ? "\n" : "");
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
            ImGui::SetClipboardText(rm.url.c_str());
            st.toast(ui::ToastLevel::Info, "Location copied");
        }
    }
    if (!rm.canLive) {
        ImGui::SameLine(0, metrics::px(12));
        ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x,
                                         p.y + r - ImGui::GetFrameHeight() * 0.5f));
        if (kit::primaryButton(label, rm.canSync && idle,
                               !rm.canSync ? "This location cannot sync"
                                           : "A sync is still running", ImVec2(bw, 0)))
            doTeamSync(st, rm.id);
        kit::itemTooltip("Brings in the team's saved changes and passes yours on. If two people "
                         "changed the same design, both versions are kept.");
    }
    ImGui::Dummy(ImVec2(0, metrics::px(2)));
    if (!rm.identityDisplay.empty())
        kit::dimText(("The team sees you as " + rm.identityDisplay + ".").c_str());
    if (rm.canLive) {
        drawLiveSession(st, rm);
    } else if (syncing) {
        kit::spinner("Exchanging changes");
    } else if (H.lastSyncRemote == rm.id && !H.lastSyncMsg.empty()) {
        kit::inlineStatus(H.lastSyncMsg.c_str(), H.lastSyncOk ? kit::Tone::Ok : kit::Tone::Err);
        for (const auto& n : H.lastSyncCopies)
            kit::inlineStatus(("Both versions kept: " + plmItemName(n)).c_str(), kit::Tone::Warn);
    } else if (rm.canSync) {
        kit::dimText("Not synced since you opened the project.");
    }
    plmBoxEnd();
    ImGui::PopID();
}

// Who has said they are working on what. A lock warns, it never blocks (contract §6.2); an
// expired one stays listed but reads as past.
void drawTeamLocks(AppState& st) {
    auto& H = g_plmHub;
    const PlmRemoteRow* me = plmTeamLockRemote();
    if (!me) {
        kit::dimText("This location does not show who is editing.");
        return;
    }
    if (H.locks.empty()) {
        kit::dimText("Nobody is editing right now. To let others know you are, open a design and "
                     "take it from the revision badge in its feature tree.");
        return;
    }
    for (const auto& l : H.locks) {
        const bool live = plmLockLive(l);
        const bool mine = !me->identityUserId.empty() && l.userId == me->identityUserId;
        const std::string name = l.display.empty() ? l.userId : l.display;
        ImGui::PushID(l.itemId.c_str());
        if (personRow(mine ? "You" : name, name,
                      teamItemName(l.itemId) + ", started " + plmWhen(l.acquiredAt),
                      live ? "Editing" : "Expired",
                      !live ? kit::Tone::Neutral : mine ? kit::Tone::Ok : kit::Tone::Warn,
                      mine && live ? "Release" : nullptr))
            doTeamUnlock(st, l.itemId);
        ImGui::PopID();
    }
    kit::dimText("A heads-up for the others. They can still open and change the design.");
}

}  // namespace

void plmDrawTeamPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureTeam(st);
    plmEnsureItems(st);   // people are shown with design names, not ids

    if (H.teamLoading && H.remotes.empty() && H.teamErr.empty()) {
        plmSpinner("Checking shared locations");
        return;
    }
    if (!H.teamErr.empty()) {
        plmError(H.teamErr);
        if (kit::secondaryButton("Try again")) {
            H.teamErr.clear();
            H.teamFetchedAt = -1.0e9;   // force the next plmEnsureTeam to refetch
        }
        return;
    }
    if (H.remotes.empty()) {
        drawNotShared();
        drawShareProjectDialog(st);
        return;
    }

    const auto locations = [&] {
        for (const auto& rm : H.remotes) {
            drawRemoteCard(st, rm);
            ImGui::Dummy(ImVec2(0, metrics::px(4)));
        }
        if (kit::secondaryButton("Share in another place...")) openShareDialog();
    };
    const auto people = [&] {
        plmBoxBegin("##team_locks", "Who is editing");
        drawTeamLocks(st);
        plmBoxEnd();
    };
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(metrics::px(6), 0));
    if (ImGui::GetContentRegionAvail().x >= metrics::px(720)) {
        if (ImGui::BeginTable("##team", 2, ImGuiTableFlags_SizingStretchProp |
                                               ImGuiTableFlags_NoPadOuterX)) {
            ImGui::TableSetupColumn("places", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("people", ImGuiTableColumnFlags_WidthStretch, 1.0f);
            ImGui::TableNextColumn();
            locations();
            ImGui::TableNextColumn();
            people();
            ImGui::EndTable();
        }
    } else {
        locations();
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        people();
    }
    ImGui::PopStyleVar();
    drawShareProjectDialog(st);
}

// ---- Settings -----------------------------------------------------------------

namespace {

// Help on the left, the control's own label carrying the choice: one selectable line of a
// short exclusive list.
bool choiceRow(const char* id, const char* label, const char* help, bool selected) {
    ImGui::PushID(id);
    const float line = ImGui::GetTextLineHeight(), r = metrics::px(8);
    const float w = ImGui::GetContentRegionAvail().x, tx = r * 2.0f + metrics::px(12);
    const float helpH = ImGui::CalcTextSize(help, nullptr, false, w - tx).y;
    const float h = line + helpH + metrics::px(14);
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##choice", ImVec2(w, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool hovered = ImGui::IsItemHovered();
    if (hovered)
        glassRowBackground(dl, ImVec2(mn.x - metrics::px(6), mn.y),
                           ImVec2(mn.x + w + metrics::px(6), mn.y + h), 6.0f);
    const ImVec2 c(mn.x + r, mn.y + metrics::px(6) + line * 0.5f);
    dl->AddCircle(c, r, Palette::toU32(selected || hovered ? palette.accent : palette.textDim), 0,
                  metrics::stroke(1.5f));
    if (selected) dl->AddCircleFilled(c, r * 0.55f, Palette::toU32(palette.accent));
    dl->AddText(ImVec2(mn.x + tx, mn.y + metrics::px(6)), Palette::toU32(palette.text), label);
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                ImVec2(mn.x + tx, mn.y + metrics::px(8) + line), Palette::toU32(palette.textDim),
                help, nullptr, w - tx);
    ImGui::PopID();
    return clicked && !selected;
}

void setAutoRecord(AppState& st, bool on) {
    auto& H = g_plmHub;
    H.busy = true;
    H.autoCommit = on;   // optimistic: plmAutoRecordSave honors it at once
    nlohmann::json p = pathParam(st);
    p["auto_commit"] = on;
    st.rpc.call("plm_settings_set", p, [&st, on](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string h;
        if (!plmOk(r, h)) {
            g_plmHub.autoCommit = !on;
            st.toast(ui::ToastLevel::Error, h);
            return;
        }
        st.toast(ui::ToastLevel::Info, on ? "Every save is now recorded in history"
                                          : "Saves are no longer recorded automatically");
        plmInvalidate();
    });
}

void setAiMode(AppState& st, const char* mode) {
    g_plmHub.busy = true;
    nlohmann::json p = pathParam(st);
    p["mode"] = mode;
    st.rpc.call("plm_set_ai_mode", p, [&st](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
        st.toast(ui::ToastLevel::Info, "Copilot help updated");
        plmInvalidate();
    });
}

void setPartPrefix(AppState& st, const std::string& prefix) {
    g_plmHub.busy = true;
    nlohmann::json p = pathParam(st);
    p["prefix"] = prefix;
    st.rpc.call("plm_scheme_set", p, [&st](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
        g_plmHub.prefixBuf[0] = '\0';   // take the stored spelling back into the box
        st.toast(ui::ToastLevel::Success, "Part numbers updated");
        plmInvalidate();
    });
}

}  // namespace

void plmDrawSettingsPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureSettings(st);
    if (!H.setErr.empty()) { plmError(H.setErr); return; }
    if (H.setGen < 0) { plmSpinner("Reading settings"); return; }

    // One readable column: these are sentences, and they stop being readable at full width.
    const float w = std::min(ImGui::GetContentRegionAvail().x, metrics::px(720));
    ImGui::BeginChild("##settings_col", ImVec2(w, 0),
                      ImGuiChildFlags_AutoResizeY, ImGuiWindowFlags_NoBackground);

    plmBoxBegin("##set_save", "Saving");
    bool on = H.autoCommit;
    if (kit::checkbox("auto", "Record every save in the project history", &on, nullptr, !H.busy))
        setAutoRecord(st, on);
    kit::dimText("Each time you save a design, a version you can return to is kept. When this is "
                 "off, only checkpoints and releases are kept.");
    plmBoxEnd();
    ImGui::Dummy(ImVec2(0, metrics::px(4)));

    plmBoxBegin("##set_ai", "Copilot help with history");
    struct Mode { const char* id; const char* label; const char* help; };
    static const Mode kModes[] = {
        {"manual", "Off", "You write every note and save every checkpoint yourself."},
        {"assisted", "Suggest", "Writes a note when you leave it empty, and points out when a "
                                "checkpoint would be useful."},
        {"managed", "Automatic", "Also saves checkpoints by itself when it finishes a task."},
    };
    for (const auto& m : kModes)
        if (choiceRow(m.id, m.label, m.help, H.aiMode == m.id) && !H.busy) setAiMode(st, m.id);
    plmBoxEnd();
    ImGui::Dummy(ImVec2(0, metrics::px(4)));

    plmBoxBegin("##set_pn", "Part numbers");
    kit::dimText("New designs are numbered in order. Pick the letters they start with; numbers "
                 "already given out stay as they are.");
    if (H.prefixBuf[0] == '\0' && !H.partPrefix.empty() && !ImGui::IsAnyItemActive())
        std::snprintf(H.prefixBuf, sizeof(H.prefixBuf), "%s", H.partPrefix.c_str());
    ImGui::SetNextItemWidth(metrics::px(140));
    ImGui::InputTextWithHint("##prefix", "PRJ", H.prefixBuf, sizeof(H.prefixBuf),
                             ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_CharsNoBlank);
    std::string clean;   // what the service keeps: capital letters and digits
    for (const char* c = H.prefixBuf; *c; ++c)
        if (std::isalnum((unsigned char)*c)) clean += *c;
    ImGui::SameLine();
    if (kit::primaryButton("Save", !clean.empty() && clean != H.partPrefix && !H.busy,
                           clean.empty() ? "Use letters or digits" : "Nothing has changed"))
        setPartPrefix(st, clean);
    if (!clean.empty())
        kit::dimText(("Example: " + clean + "-0001, " + clean + "-0002").c_str());
    plmBoxEnd();
    ImGui::Dummy(ImVec2(0, metrics::px(4)));

    if (plmBoxBegin("##set_team", "Sharing", "Open team")) H.page = PlmPage::Team;
    if (H.remotes.empty()) {
        kit::dimText("Only this computer has the project. Share it from the Team page.");
    } else {
        for (const auto& rm : H.remotes)
            kit::keyValueRow(shownPlaceName(rm.name).c_str(), teamKindLabel(rm.kind));
    }
    plmBoxEnd();
    ImGui::EndChild();
}

// ---- Planning (kanban + milestones) -------------------------------------------

namespace {

void planCall(AppState& st, const char* op, const char* entity,
              const nlohmann::json& data, const std::string& id = "") {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true;
    nlohmann::json p = pathParam(st);
    p["op"] = op;
    p["entity"] = entity;
    if (!data.is_null()) p["data"] = data;
    if (!id.empty()) p["id"] = id;
    const bool newTask = std::strcmp(op, "create") == 0 && std::strcmp(entity, "task") == 0;
    st.rpc.call("plm_plan", p, [&st, newTask](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string h;
        if (!plmOk(r, h)) st.toast(ui::ToastLevel::Error, h);
        else if (newTask) st.toast(ui::ToastLevel::Success, "Task added to To do");
        plmInvalidate();   // after a refusal too: the board may already show the change
    });
}

// ---- words for the stored codes --------------------------------------------------

struct Word { const char* code; const char* label; kit::Tone tone; };
constexpr Word kStatusWords[] = {
    {"todo", "To do", kit::Tone::Neutral},
    {"doing", "In progress", kit::Tone::Accent},
    {"blocked", "Blocked", kit::Tone::Err},
    {"done", "Done", kit::Tone::Ok},
};
constexpr Word kPriorityWords[] = {
    {"p3", "Low", kit::Tone::Neutral},
    {"p2", "Normal", kit::Tone::Neutral},
    {"p1", "High", kit::Tone::Warn},
    {"p0", "Urgent", kit::Tone::Err},
};
constexpr Word kSeverityWords[] = {
    {"low", "Minor", kit::Tone::Neutral},
    {"med", "Moderate", kit::Tone::Neutral},
    {"high", "Serious", kit::Tone::Warn},
    {"critical", "Critical", kit::Tone::Err},
};
constexpr int kDefaultWord = 1;   // normal priority, moderate severity
constexpr int kDoneColumn = 3;

template <int N>
int wordIndex(const Word (&words)[N], const std::string& code, int fallback) {
    for (int i = 0; i < N; ++i) if (code == words[i].code) return i;
    return fallback;
}

template <int N>
bool wordCombo(const char* id, const Word (&words)[N], int* sel, float w) {
    const char* labels[N];
    for (int i = 0; i < N; ++i) labels[i] = words[i].label;
    return kit::enumCombo(id, sel, labels, N, w);
}

// Whole days from today (local) to a "YYYY-MM-DD" date. False when it does not parse.
bool daysUntil(const std::string& isoDate, int* days) {
    const long long due = plmIsoToUnix(isoDate.substr(0, 10) + "T00:00:00Z");
    std::tm now{};
    if (due == 0 || !chudware::util::localTime(std::time(nullptr), now)) return false;
    char today[32];
    std::snprintf(today, sizeof(today), "%04d-%02d-%02dT00:00:00Z", now.tm_year + 1900,
                  now.tm_mon + 1, now.tm_mday);
    *days = (int)((due - plmIsoToUnix(today)) / 86400);
    return true;
}

// "Due Jan 12, 2027, in 12 days" / "3 days late". Only an open milestone can be late.
std::string dueWords(const PlmMilestoneRow& m, kit::Tone* tone) {
    *tone = kit::Tone::Neutral;
    if (m.due.empty()) return "No due date";
    std::string out = "Due " + plmDay(m.due);
    int days = 0;
    if (m.status == "done" || !daysUntil(m.due, &days)) return out;
    if (days < 0) {
        *tone = kit::Tone::Err;
        return out + ", " + plmCount(-days, "day late", "days late");
    }
    if (days <= 7) *tone = kit::Tone::Warn;
    if (days == 0) return out + ", today";
    if (days == 1) return out + ", tomorrow";
    return out + ", in " + plmCount(days, "day", "days");
}

// A compact, interactive calendar popup bound to a "YYYY-MM-DD" text buffer.
// The trigger button shows the current value (or a hint); the popup lets the
// user page months and click a day. Returns true when the value changed.
bool plmDatePicker(const char* id, char* buf, size_t n) {
    const float S = ui::uiScale;
    bool changed = false;

    // parse the buffer (fall back to today for the initial view)
    int y = 0, mo = 0, d = 0;
    bool haveVal = (std::sscanf(buf, "%d-%d-%d", &y, &mo, &d) == 3 &&
                    mo >= 1 && mo <= 12 && d >= 1 && d <= 31);
    const std::time_t tt = std::time(nullptr);
    std::tm now{};
    const bool haveNow = chudware::util::localTime(tt, now);
    if (!haveVal) {
        if (!haveNow) return false;
        y = now.tm_year + 1900;
        mo = now.tm_mon + 1;
        d = 0;
    }

    ImGui::PushID(id);
    // view state (month being browsed) lives in ImGui storage, keyed per widget
    ImGuiStorage* store = ImGui::GetStateStorage();
    ImGuiID kY = ImGui::GetID("vy"), kM = ImGui::GetID("vm");
    const std::string label = haveVal ? plmDay(buf) : std::string("Due date...");
    if (kit::secondaryButton(label.c_str(), true, nullptr, ImVec2(150 * S, 0))) {
        store->SetInt(kY, y);
        store->SetInt(kM, mo);
        ImGui::OpenPopup("##cal");
    }

    if (ImGui::BeginPopup("##cal")) {
        // Fixed cell geometry + a tight, uniform column pitch so the weekday header,
        // the leading blanks and the day buttons all sit on the SAME grid. (The default
        // 8px ItemSpacing plus variable-width header text made the columns drift, which
        // read as the day numbers being off-centre under their headers.)
        const float kCell = 26 * S, kCellH = 22 * S, kGap = 2 * S;
        const float kGridW = kCell * 7 + kGap * 6;  // full week row width
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kGap, kGap));
        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.5f, 0.5f));

        int vy = store->GetInt(kY, y), vm = store->GetInt(kM, mo);
        // header: < Month Year >  (arrows pinned to the grid edges, title centred between)
        if (ImGui::ArrowButton("##pm", ImGuiDir_Left)) {
            if (--vm < 1) { vm = 12; --vy; }
            store->SetInt(kY, vy); store->SetInt(kM, vm);
        }
        static const char* kMon[] = {"Jan","Feb","Mar","Apr","May","Jun",
                                     "Jul","Aug","Sep","Oct","Nov","Dec"};
        char hdr[32]; std::snprintf(hdr, sizeof(hdr), "%s %d", kMon[vm - 1], vy);
        float hw = ImGui::CalcTextSize(hdr).x;
        float rowX0 = ImGui::GetCursorPosX();  // left edge of the arrow just drawn's row
        ImGui::SameLine();
        ImGui::SetCursorPosX(rowX0 + (kGridW - hw) * 0.5f);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(hdr);
        ImGui::SameLine(rowX0 + kGridW - ImGui::GetFrameHeight());
        if (ImGui::ArrowButton("##nm", ImGuiDir_Right)) {
            if (++vm > 12) { vm = 1; ++vy; }
            store->SetInt(kY, vy); store->SetInt(kM, vm);
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        // Every cell (weekday label and day number) is drawn the same way: reserve a
        // fixed square with a Dummy/InvisibleButton, then draw the glyph centred both
        // horizontally AND vertically inside that square via the draw list. This is
        // immune to font metrics / ButtonTextAlign quirks — the number always sits
        // dead-centre in its box.
        auto centreText = [&](ImVec2 rmin, ImVec2 rmax, const char* txt, ImU32 col) {
            ImVec2 ts = ImGui::CalcTextSize(txt);
            dl->AddText(ImVec2((rmin.x + rmax.x - ts.x) * 0.5f,
                               (rmin.y + rmax.y - ts.y) * 0.5f), col, txt);
        };

        // weekday header
        static const char* kDow[] = {"Su","Mo","Tu","We","Th","Fr","Sa"};
        ImU32 dimCol = ImGui::ColorConvertFloat4ToU32(
            ImVec4(palette.textDim[0], palette.textDim[1], palette.textDim[2], 1.0f));
        for (int i = 0; i < 7; ++i) {
            if (i) ImGui::SameLine();
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(kCell, kCellH));
            centreText(p, ImVec2(p.x + kCell, p.y + kCellH), kDow[i], dimCol);
        }

        // day grid — first weekday + day count via std::tm normalisation
        std::tm first{}; first.tm_year = vy - 1900; first.tm_mon = vm - 1;
        first.tm_mday = 1; std::mktime(&first);
        int lead = first.tm_wday;  // 0=Sun
        static const int mdays[] = {31,28,31,30,31,30,31,31,30,31,30,31};
        int dim = mdays[vm - 1];
        if (vm == 2 && ((vy % 4 == 0 && vy % 100 != 0) || vy % 400 == 0)) dim = 29;

        ImU32 txtCol = ImGui::ColorConvertFloat4ToU32(
            ImVec4(palette.text[0], palette.text[1], palette.text[2], 1.0f));
        int cell = 0;
        for (int i = 0; i < lead; ++i, ++cell) {
            if (cell % 7) ImGui::SameLine();
            ImGui::Dummy(ImVec2(kCell, kCellH));
        }
        for (int day = 1; day <= dim; ++day, ++cell) {
            if (cell % 7) ImGui::SameLine();
            ImGui::PushID(day);
            bool isSel = (haveVal && vy == y && vm == mo && day == d);
            bool isToday = haveNow && vy == now.tm_year + 1900 && vm == now.tm_mon + 1 &&
                           day == now.tm_mday;
            ImVec2 rmin = ImGui::GetCursorScreenPos();
            bool click = ImGui::InvisibleButton("##d", ImVec2(kCell, kCellH));
            ImVec2 rmax(rmin.x + kCell, rmin.y + kCellH);
            bool hov = ImGui::IsItemHovered();
            if (isSel)
                dl->AddRectFilled(rmin, rmax, ImGui::ColorConvertFloat4ToU32(
                    ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.85f)), 4 * S);
            else if (isToday)
                dl->AddRectFilled(rmin, rmax, ImGui::ColorConvertFloat4ToU32(
                    ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.28f)), 4 * S);
            else if (hov)
                dl->AddRectFilled(rmin, rmax, ImGui::ColorConvertFloat4ToU32(
                    ImVec4(palette.text[0], palette.text[1], palette.text[2], 0.10f)), 4 * S);
            char db[4]; std::snprintf(db, sizeof(db), "%d", day);
            centreText(rmin, rmax, db, txtCol);
            if (click) {
                std::snprintf(buf, n, "%04d-%02d-%02d", vy, vm, day);
                changed = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopID();
        }
        ImGui::PopStyleVar(2);
        if (haveVal && kit::secondaryButton("No date")) {
            buf[0] = '\0';
            changed = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return changed;
}

// ---- the details window ----------------------------------------------------------
//
// One editor for all three kinds. It works on its own copy and saves on "Save", so typing
// never fights a refresh of the lists behind it.
struct PlanEditor {
    enum class Kind { Task, Issue, Milestone } kind = Kind::Task;
    std::string id, assigneeWas;
    char title[192] = {}, notes[1024] = {}, assignee[96] = {}, due[32] = {};
    int  status = 0, level = kDefaultWord;
    std::string milestoneId;
    bool open = false;      // OpenPopup is due
};
PlanEditor s_edit;

const char* editorEntity(PlanEditor::Kind k) {
    return k == PlanEditor::Kind::Task ? "task" : k == PlanEditor::Kind::Issue ? "issue"
                                                                             : "milestone";
}

template <size_t N>
void setBuf(char (&buf)[N], const std::string& s) { std::snprintf(buf, N, "%s", s.c_str()); }

void editTask(const PlmTaskRow& t) {
    s_edit = PlanEditor{};
    s_edit.kind = PlanEditor::Kind::Task;
    s_edit.id = t.id;
    setBuf(s_edit.title, t.title);
    setBuf(s_edit.notes, t.body);
    setBuf(s_edit.assignee, t.assignee);
    s_edit.assigneeWas = t.assignee;
    s_edit.status = wordIndex(kStatusWords, t.status, 0);
    s_edit.level = wordIndex(kPriorityWords, t.priority, kDefaultWord);
    s_edit.milestoneId = t.milestoneId;
    s_edit.open = true;
}

void editIssue(const PlmIssueRow& is) {
    s_edit = PlanEditor{};
    s_edit.kind = PlanEditor::Kind::Issue;
    s_edit.id = is.id;
    setBuf(s_edit.title, is.title);
    setBuf(s_edit.notes, is.body);
    setBuf(s_edit.assignee, is.assignee);
    s_edit.assigneeWas = is.assignee;
    s_edit.status = is.state == "closed" ? 1 : 0;
    s_edit.level = wordIndex(kSeverityWords, is.severity, kDefaultWord);
    s_edit.open = true;
}

void editMilestone(const PlmMilestoneRow& m) {
    s_edit = PlanEditor{};
    s_edit.kind = PlanEditor::Kind::Milestone;
    s_edit.id = m.id;
    setBuf(s_edit.title, m.title);
    setBuf(s_edit.notes, m.notes);
    setBuf(s_edit.due, m.due);
    s_edit.status = m.status == "done" ? 1 : 0;
    s_edit.open = true;
}

void saveEditor(AppState& st) {
    const auto k = s_edit.kind;
    nlohmann::json d = {{"title", s_edit.title}};
    d[k == PlanEditor::Kind::Milestone ? "notes" : "body"] = s_edit.notes;
    if (k == PlanEditor::Kind::Task) {
        d["status"] = kStatusWords[s_edit.status].code;
        d["priority"] = kPriorityWords[s_edit.level].code;
        if (s_edit.milestoneId.empty()) d["milestone_id"] = nullptr;
        else d["milestone_id"] = s_edit.milestoneId;
    } else if (k == PlanEditor::Kind::Issue) {
        d["state"] = s_edit.status ? "closed" : "open";
        d["severity"] = kSeverityWords[s_edit.level].code;
    } else {
        d["status"] = s_edit.status ? "done" : "open";
        d["due"] = s_edit.due;
    }
    // Sent only when it changed: the stored person carries more than the name shown here.
    if (k != PlanEditor::Kind::Milestone && s_edit.assigneeWas != s_edit.assignee) {
        if (s_edit.assignee[0]) d["assignee"] = s_edit.assignee;
        else d["assignee"] = nullptr;
    }
    planCall(st, "update", editorEntity(k), d, s_edit.id);
}

// Everyone already named in the plan or its history, for one-click assignment.
std::vector<std::string> knownPeople() {
    const auto& H = g_plmHub;
    std::vector<std::string> out;
    const auto add = [&](const std::string& n) {
        if (!n.empty() && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
    };
    for (const auto& t : H.allTasks) add(t.assignee);
    for (const auto& i : H.issues) add(i.assignee);
    for (const auto& e : H.overview.recent) if (e.authorKind != "ai") add(e.author);
    return out;
}

void editorLabel(const char* text) {
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    kit::dimText(text);
}

void drawPlanEditor(AppState& st) {
    auto& H = g_plmHub;
    using Kind = PlanEditor::Kind;
    static const char* kTitles[] = {"Task details###plm_plan_edit", "Issue details###plm_plan_edit",
                                    "Milestone details###plm_plan_edit"};
    const char* title = kTitles[(int)s_edit.kind];
    if (s_edit.open) { ImGui::OpenPopup(title); s_edit.open = false; }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
                            ImVec2(0.5f, 0.5f));
    const float w = metrics::px(440);
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    bool stay = true;
    if (!ImGui::BeginPopupModal(title, &stay, ImGuiWindowFlags_NoResize |
                                                  ImGuiWindowFlags_AlwaysAutoResize))
        return;
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##title", "Title", s_edit.title, sizeof(s_edit.title));

    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float half = (ImGui::GetContentRegionAvail().x - gap) * 0.5f;
    if (s_edit.kind == Kind::Task) {
        ImGui::BeginGroup();
        editorLabel("Status");
        wordCombo("##status", kStatusWords, &s_edit.status, half);
        ImGui::EndGroup();
        ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        editorLabel("Priority");
        wordCombo("##level", kPriorityWords, &s_edit.level, half);
        ImGui::EndGroup();
        editorLabel("Milestone");
        std::vector<const char*> names{"None"};
        int sel = 0;
        for (const auto& m : H.milestones) {
            if (m.id == s_edit.milestoneId) sel = (int)names.size();
            names.push_back(m.title.c_str());
        }
        if (kit::enumCombo("##ms", &sel, names.data(), (int)names.size(),
                           ImGui::GetContentRegionAvail().x))
            s_edit.milestoneId = sel > 0 ? H.milestones[sel - 1].id : std::string();
    } else if (s_edit.kind == Kind::Issue) {
        static const char* kStates[] = {"Open", "Resolved"};
        ImGui::BeginGroup();
        editorLabel("State");
        kit::enumCombo("##status", &s_edit.status, kStates, 2, half);
        ImGui::EndGroup();
        ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        editorLabel("How serious");
        wordCombo("##level", kSeverityWords, &s_edit.level, half);
        ImGui::EndGroup();
    } else {
        static const char* kStates[] = {"Open", "Complete"};
        ImGui::BeginGroup();
        editorLabel("State");
        kit::enumCombo("##status", &s_edit.status, kStates, 2, half);
        ImGui::EndGroup();
        ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        editorLabel("Due date");
        plmDatePicker("##due", s_edit.due, sizeof(s_edit.due));
        ImGui::EndGroup();
    }
    if (s_edit.kind != Kind::Milestone) {
        editorLabel("Assigned to");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##who", "Nobody", s_edit.assignee, sizeof(s_edit.assignee));
        bool first = true;
        for (const auto& name : knownPeople()) {
            if (name == s_edit.assignee) continue;
            const float need = ImGui::CalcTextSize(name.c_str()).x + kit::padX() * 2.0f;
            if (!first && ImGui::GetItemRectMax().x + gap + need <
                              ImGui::GetWindowPos().x + ImGui::GetContentRegionMax().x)
                ImGui::SameLine();
            first = false;
            bool on = false;
            if (kit::toggleChip(name.c_str(), &on)) setBuf(s_edit.assignee, name);
        }
    }
    editorLabel("Notes");
    ImGui::InputTextMultiline("##notes", s_edit.notes, sizeof(s_edit.notes),
                              ImVec2(-1, ImGui::GetTextLineHeight() * 4.0f));
    kit::gapSection();

    if (kit::primaryButton("Save", s_edit.title[0] && !H.busy,
                           H.busy ? "Still saving the last change" : "Give it a title first")) {
        saveEditor(st);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    // Esc in an open calendar or confirmation closes only that.
    const bool front = ImGui::IsWindowFocused(ImGuiFocusedFlags_ChildWindows |
                                              ImGuiFocusedFlags_NoPopupHierarchy);
    if (kit::secondaryButton("Cancel") ||
        (front && ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ImGui::CloseCurrentPopup();
    const char* del = "Delete...";
    ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(del).x -
                    kit::padX() * 2.0f - metrics::px(4));
    static const char* kAsk[] = {"Delete this task?", "Delete this issue?",
                                 "Delete this milestone? Its tasks stay on the board."};
    if (plmConfirmAction("remove", del, kAsk[(int)s_edit.kind], "Delete")) {
        planCall(st, "delete", editorEntity(s_edit.kind), nullptr, s_edit.id);
        ImGui::CloseCurrentPopup();
    }
    if (!stay) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// ---- shared pieces ---------------------------------------------------------------

// Title box, an optional picker drawn by the caller, and the button, on one line.
template <size_t N, typename Picker>
bool addRow(const char* id, const char* hint, const char* button, char (&buf)[N], float pickerW,
            Picker picker) {
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float btnW = ImGui::CalcTextSize(button).x + kit::padX() * 2.0f + metrics::px(12);
    ImGui::PushID(id);
    ImGui::SetNextItemWidth(std::max(metrics::px(120), ImGui::GetContentRegionAvail().x -
                                                           pickerW - btnW - gap * 2.0f));
    const bool enter = ImGui::InputTextWithHint("##title", hint, buf, N,
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    picker();
    ImGui::SameLine();
    const bool ready = buf[0] && !g_plmHub.busy;
    const bool hit = kit::primaryButton(button, ready,
        g_plmHub.busy ? "Still saving the last change" : "Type a title first", ImVec2(btnW, 0));
    ImGui::PopID();
    return (hit || enter) && ready;
}

const PlmMilestoneRow* findMilestone(const std::string& id) {
    if (!id.empty())
        for (const auto& m : g_plmHub.milestones) if (m.id == id) return &m;
    return nullptr;
}

void cardFace(ImDrawList* dl, ImVec2 mn, ImVec2 mx, bool hovered) {
    const float round = metrics::rounding(8);
    dl->AddRectFilled(mn, mx, Palette::toU32(palette.panelBg), round);
    dl->AddRect(mn, mx, hovered ? Palette::toU32(palette.accentMid) : controlBorderU32(), round,
                0, metrics::stroke(1.0f));
}

// A pill at a screen position, for cards painted straight onto the draw list. Returns width.
float pillAt(ImDrawList* dl, ImVec2 rightTop, const char* text, kit::Tone tone) {
    const ImVec2 ts = ImGui::CalcTextSize(text);
    const float px = metrics::px(7), py = metrics::px(1);
    const ImVec2 mn(rightTop.x - ts.x - px * 2.0f, rightTop.y);
    const ImVec2 mx(rightTop.x, rightTop.y + ts.y + py * 2.0f);
    dl->AddRectFilled(mn, mx, kit::toneU32(tone, 0.16f), kit::chipRound());
    dl->AddText(ImVec2(mn.x + px, mn.y + py), kit::toneU32(tone), text);
    return mx.x - mn.x;
}

// Clicked, and not the end of a drag that happened to finish over the same card.
bool clickedNotDragged(bool clicked) {
    const ImGuiIO& io = ImGui::GetIO();
    return clicked && io.MouseDragMaxDistanceSqr[0] < io.MouseDragThreshold * io.MouseDragThreshold;
}

// ---- tasks board -----------------------------------------------------------------

constexpr const char* kTaskPayload = "PLM_TASK";
constexpr size_t kDonePreview = 6;   // finished work folds away past this many cards
bool s_showAllDone = false;

void moveTask(AppState& st, const std::string& id, int column) {
    auto& H = g_plmHub;
    if (H.busy) return;
    for (auto& t : H.allTasks)
        if (t.id == id) {
            if (t.status == kStatusWords[column].code) return;
            t.status = kStatusWords[column].code;   // shown at once; a refusal refetches
        }
    planCall(st, "update", "task", {{"status", kStatusWords[column].code}}, id);
}

struct TaskCardGeom {
    float pad, mark, textX, textW, titleH, footH, h;
    const char* flag;               // "High" / "Urgent", else null
    const PlmMilestoneRow* ms;
};

TaskCardGeom taskCardGeom(const PlmTaskRow& t, float w) {
    TaskCardGeom g{};
    g.pad = metrics::px(10);
    g.mark = metrics::px(16);
    g.textX = g.pad + g.mark + metrics::px(8);
    g.textW = w - g.textX - g.pad;
    g.titleH = ImGui::CalcTextSize(t.title.c_str(), nullptr, false, g.textW).y;
    const int pri = wordIndex(kPriorityWords, t.priority, kDefaultWord);
    g.flag = pri >= 2 ? kPriorityWords[pri].label : nullptr;
    g.ms = findMilestone(t.milestoneId);
    const float line = ImGui::GetTextLineHeight();
    g.footH = (!t.assignee.empty() || g.flag) ? metrics::px(24) : 0.0f;
    if (g.ms) g.footH += line + metrics::px(4);
    g.h = g.pad * 2.0f + g.titleH + (g.footH > 0.0f ? metrics::px(6) + g.footH : 0.0f);
    return g;
}

void drawTaskCard(AppState& st, const PlmTaskRow& t, const TaskCardGeom& g, int column, float w) {
    ImGui::PushID(t.id.c_str());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    const ImVec2 mx(mn.x + w, mn.y + g.h);
    ImGui::SetNextItemAllowOverlap();
    const bool open = clickedNotDragged(ImGui::InvisibleButton("##card", ImVec2(w, g.h)));
    const bool hovered = ImGui::IsItemHovered();
    const bool dragging = ImGui::BeginDragDropSource();
    if (dragging) {
        ImGui::SetDragDropPayload(kTaskPayload, t.id.c_str(), t.id.size() + 1);
        ImGui::TextUnformatted(t.title.c_str());
        ImGui::EndDragDropSource();
    }
    const ImVec2 after = ImGui::GetCursorScreenPos();
    cardFace(dl, mn, mx, hovered || dragging);

    // The round mark finishes a task (or puts it back) without opening anything.
    const bool done = column == kDoneColumn;
    const ImVec2 c(mn.x + g.pad + g.mark * 0.5f, mn.y + g.pad + ImGui::GetTextLineHeight() * 0.5f);
    ImGui::SetCursorScreenPos(ImVec2(c.x - g.mark * 0.75f, c.y - g.mark * 0.75f));
    const bool toggled = ImGui::InvisibleButton("##done", ImVec2(g.mark * 1.5f, g.mark * 1.5f));
    const bool markHot = ImGui::IsItemHovered();
    if (markHot) ImGui::SetTooltip(done ? "Move back to To do" : "Mark as done");
    if (done) {
        dl->AddCircleFilled(c, g.mark * 0.5f, Palette::toU32(palette.statusOk));
        const float r = g.mark * 0.25f;
        const ImVec4 fill(palette.statusOk[0], palette.statusOk[1], palette.statusOk[2], 1.0f);
        const ImU32 ink = ImGui::GetColorU32(maxContrastTextOn(fill));
        const ImVec2 pts[] = {ImVec2(c.x - r, c.y), ImVec2(c.x - r * 0.2f, c.y + r * 0.8f),
                              ImVec2(c.x + r, c.y - r * 0.7f)};
        dl->AddPolyline(pts, 3, ink, 0, metrics::stroke(1.8f));
    } else {
        dl->AddCircle(c, g.mark * 0.5f, Palette::toU32(markHot ? palette.statusOk : palette.textDim),
                      0, metrics::stroke(1.5f));
    }

    const float tx = mn.x + g.textX;
    float y = mn.y + g.pad;
    dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(tx, y),
                Palette::toU32(done ? palette.textDim : palette.text), t.title.c_str(), nullptr,
                g.textW);
    y += g.titleH + metrics::px(6);
    const float line = ImGui::GetTextLineHeight();
    if (g.ms) {
        plmDrawIcon(dl, "milestone_flag", ImVec2(tx + metrics::px(7), y + line * 0.5f),
                    metrics::px(14), Palette::toU32(palette.textDim));
        plmTextAt(dl, nullptr, ImVec2(tx + metrics::px(19), y), Palette::toU32(palette.textDim),
                  g.ms->title, g.textW - metrics::px(19));
        y += line + metrics::px(4);
    }
    if (!t.assignee.empty() || g.flag) {
        const float cy = y + metrics::px(12);
        float right = tx + g.textW;
        if (g.flag) {
            const kit::Tone tone = kPriorityWords[wordIndex(kPriorityWords, t.priority, 1)].tone;
            right -= pillAt(dl, ImVec2(right, cy - line * 0.5f - metrics::px(1)), g.flag, tone) +
                     metrics::px(6);
        }
        if (!t.assignee.empty()) {
            const float r = metrics::px(10);
            plmDrawAvatar(dl, t.assignee, ImVec2(tx + r, cy), r);
            const float nx = tx + r * 2.0f + metrics::px(6);
            plmTextAt(dl, nullptr, ImVec2(nx, cy - line * 0.5f), Palette::toU32(palette.textDim),
                      t.assignee, right - nx);
        }
    }
    ImGui::SetCursorScreenPos(after);
    if (toggled) moveTask(st, t.id, done ? 0 : kDoneColumn);
    else if (open) editTask(t);
    ImGui::PopID();
}

void drawTasks(AppState& st) {
    auto& H = g_plmHub;
    static int s_priority = kDefaultWord;
    const float pickW = metrics::px(110);
    if (addRow("newtask", "What needs doing?", "Add task", H.newTaskTitle, pickW, [&] {
            wordCombo("##pri", kPriorityWords, &s_priority, pickW);
            kit::itemTooltip("How important this task is");
        })) {
        planCall(st, "create", "task", {{"title", H.newTaskTitle},
                                        {"priority", kPriorityWords[s_priority].code}});
        H.newTaskTitle[0] = '\0';
        s_priority = kDefaultWord;
    }
    kit::dimText("Drag a card to another column as the work moves on. Click one to change it.");
    ImGui::Dummy(ImVec2(0, metrics::px(2)));

    static const char* kEmpty[] = {
        "Add the next thing to do above.",
        "Drag a card here when you start on it.",
        "Nothing is stuck. Put work here that waits on something.",
        "Finished work collects here.",
    };
    // Sort a local view, highest priority first; H.allTasks is shared with other pages.
    std::vector<const PlmTaskRow*> cols[4];
    for (const auto& t : H.allTasks) cols[wordIndex(kStatusWords, t.status, 0)].push_back(&t);
    for (auto& c : cols)
        std::stable_sort(c.begin(), c.end(), [](const PlmTaskRow* a, const PlmTaskRow* b) {
            return wordIndex(kPriorityWords, a->priority, 1) >
                   wordIndex(kPriorityWords, b->priority, 1);
        });

    const float gap = metrics::px(12), pad = metrics::px(8), cardGap = metrics::px(8);
    const float space = ImGui::GetContentRegionAvail().x;
    const int across = space >= metrics::px(720) ? 4 : space >= metrics::px(400) ? 2 : 1;
    const float colW = std::floor((space - gap * (across - 1)) / across);
    const float cardW = colW - pad * 2.0f;
    const float line = ImGui::GetTextLineHeight(), headH = line + metrics::px(18);
    const float moreH = ImGui::GetFrameHeight() + cardGap;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool dragging = ImGui::GetDragDropPayload() &&
                          ImGui::GetDragDropPayload()->IsDataType(kTaskPayload);

    for (int row = 0; row < 4; row += across) {
        // Measure first: columns side by side share the height of the fullest one.
        std::vector<TaskCardGeom> geoms[4];
        size_t shown[4] = {};
        float bodyH = metrics::px(84);
        for (int c = row; c < row + across; ++c) {
            shown[c] = c == kDoneColumn && !s_showAllDone ? std::min(kDonePreview, cols[c].size())
                                                          : cols[c].size();
            float h = pad;
            for (size_t i = 0; i < shown[c]; ++i) {
                geoms[c].push_back(taskCardGeom(*cols[c][i], cardW));
                h += geoms[c].back().h + cardGap;
            }
            if (c == kDoneColumn && cols[c].size() > kDonePreview) h += moreH;
            bodyH = std::max(bodyH, h);
        }
        const ImVec2 org = ImGui::GetCursorScreenPos();
        for (int c = row; c < row + across; ++c) {
            const Word& word = kStatusWords[c];
            const ImVec2 mn(org.x + (c - row) * (colW + gap), org.y);
            const ImVec2 mx(mn.x + colW, mn.y + headH + bodyH);
            const float round = metrics::rounding(10);
            dl->AddRectFilled(mn, mx, Palette::toU32(palette.frameBg), round);
            dl->AddRect(mn, mx, controlBorderU32(0.5f), round, 0, metrics::stroke(1.0f));

            const float dot = metrics::px(4), cy = mn.y + headH * 0.5f;
            dl->AddCircleFilled(ImVec2(mn.x + pad + dot + metrics::px(2), cy), dot,
                                kit::toneU32(word.tone));
            const float hx = mn.x + pad + dot * 2.0f + metrics::px(10);
            plmTextAt(dl, st.fonts.medium, ImVec2(hx, cy - line * 0.5f),
                      Palette::toU32(palette.text), word.label, colW * 0.7f);
            const std::string count = std::to_string(cols[c].size());
            dl->AddText(ImVec2(mx.x - pad - metrics::px(4) - ImGui::CalcTextSize(count.c_str()).x,
                               cy - line * 0.5f), Palette::toU32(palette.textDim), count.c_str());

            ImGui::PushID(c);
            float y = mn.y + headH;
            for (size_t i = 0; i < shown[c]; ++i) {
                ImGui::SetCursorScreenPos(ImVec2(mn.x + pad, y));
                drawTaskCard(st, *cols[c][i], geoms[c][i], c, cardW);
                y += geoms[c][i].h + cardGap;
            }
            if (cols[c].empty()) {
                const std::string text = kEmpty[c];
                dl->AddText(ImGui::GetFont(), ImGui::GetFontSize(),
                            ImVec2(mn.x + pad + metrics::px(4), y + metrics::px(4)),
                            Palette::toU32(palette.textDim), text.c_str(), nullptr,
                            cardW - metrics::px(8));
            }
            if (c == kDoneColumn && cols[c].size() > kDonePreview) {
                ImGui::SetCursorScreenPos(ImVec2(mn.x + pad, y));
                const std::string label = s_showAllDone ? std::string("Show fewer")
                    : "Show all " + std::to_string(cols[c].size());
                if (kit::secondaryButton(label.c_str())) s_showAllDone = !s_showAllDone;
            }
            // The whole column takes the drop, not just the gaps between its cards.
            if (dragging) {
                const ImRect area(mn, mx);
                if (ImGui::BeginDragDropTargetCustom(area, ImGui::GetID("##drop"))) {
                    const ImGuiPayload* p = ImGui::AcceptDragDropPayload(
                        kTaskPayload, ImGuiDragDropFlags_AcceptBeforeDelivery |
                                          ImGuiDragDropFlags_AcceptNoDrawDefaultRect);
                    if (p) {
                        dl->AddRect(mn, mx, Palette::toU32(palette.accent), round, 0,
                                    metrics::stroke(2.0f));
                        if (p->IsDelivery())
                            moveTask(st, static_cast<const char*>(p->Data), c);
                    }
                    ImGui::EndDragDropTarget();
                }
            }
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(org);
        ImGui::Dummy(ImVec2(space, headH + bodyH));
        ImGui::Dummy(ImVec2(0, metrics::px(2)));
    }
}

// ---- issues ----------------------------------------------------------------------

float plainButtonW(const char* label) {
    return ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f + metrics::px(4);
}

// One line of a list with its buttons at the right end. Returns true when the row itself was
// clicked; *action is the button pressed (0 or 1), else -1.
bool listRow(const std::string& title, const std::string& sub, const char* chip, kit::Tone tone,
             float chipCol, const char* first, const char* second, bool dim, int* action) {
    *action = -1;
    const float line = ImGui::GetTextLineHeight(), h = line * 2.0f + metrics::px(16);
    const float w = ImGui::GetContentRegionAvail().x, gap = metrics::px(6);
    const float w1 = first ? plainButtonW(first) : 0.0f, w2 = second ? plainButtonW(second) : 0.0f;
    const float actionsW = w1 + w2 + (first && second ? gap : 0.0f);
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemAllowOverlap();
    const bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (ImGui::IsItemHovered())
        glassRowBackground(dl, ImVec2(mn.x - metrics::px(6), mn.y),
                           ImVec2(mn.x + w + metrics::px(6), mn.y + h), 6.0f);
    const ImVec2 after = ImGui::GetCursorScreenPos();
    if (chip) pillAt(dl, ImVec2(mn.x + ImGui::CalcTextSize(chip).x + metrics::px(14),
                                mn.y + (h - line) * 0.5f - metrics::px(1)), chip, tone);
    const float tx = mn.x + chipCol, tw = w - chipCol - actionsW - metrics::px(10);
    plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(7)),
              Palette::toU32(dim ? palette.textDim : palette.text), title, tw);
    plmTextAt(dl, nullptr, ImVec2(tx, mn.y + metrics::px(9) + line),
              Palette::toU32(palette.textDim), sub, tw);
    ImGui::SetCursorScreenPos(ImVec2(mn.x + w - actionsW,
                                     mn.y + (h - ImGui::GetFrameHeight()) * 0.5f));
    if (first && kit::secondaryButton(first, !g_plmHub.busy, nullptr, ImVec2(w1, 0))) *action = 0;
    if (second) {
        if (first) ImGui::SameLine(0, gap);
        if (kit::secondaryButton(second, !g_plmHub.busy, nullptr, ImVec2(w2, 0))) *action = 1;
    }
    ImGui::SetCursorScreenPos(after);
    return clicked;
}

void drawIssueLine(AppState& st, const PlmIssueRow& is, float chipCol) {
    const bool closed = is.state == "closed";
    const Word& sev = kSeverityWords[wordIndex(kSeverityWords, is.severity, kDefaultWord)];
    ImGui::PushID(is.id.c_str());
    int action = -1;
    const std::string who = is.assignee.empty() ? "Nobody assigned" : "Assigned to " + is.assignee;
    const bool open = listRow(is.title, who, sev.label, closed ? kit::Tone::Neutral : sev.tone,
                              chipCol, closed ? nullptr : "Make a task",
                              closed ? "Reopen" : "Resolve", closed, &action);
    if (action == 0)
        planCall(st, "create", "task",
                 {{"title", is.title},
                  {"links", nlohmann::json::array({{{"kind", "issue"}, {"id", is.id}}})}});
    else if (action == 1)
        planCall(st, "update", "issue", {{"state", closed ? "open" : "closed"}}, is.id);
    else if (open) editIssue(is);
    ImGui::PopID();
}

void drawIssues(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureGit(st);
    const float pickW = metrics::px(120);
    if (addRow("newissue", "What is wrong?", "Report issue", H.newIssueTitle, pickW, [&] {
            wordCombo("##sev", kSeverityWords, &H.newIssueSev, pickW);
            kit::itemTooltip("How serious this problem is");
        })) {
        planCall(st, "create", "issue", {{"title", H.newIssueTitle},
                                         {"severity", kSeverityWords[H.newIssueSev].code}});
        H.newIssueTitle[0] = '\0';
        H.newIssueSev = kDefaultWord;
    }
    ImGui::Dummy(ImVec2(0, metrics::px(4)));

    // Most serious first, without reordering the shared rows.
    std::vector<const PlmIssueRow*> open, closed;
    for (const auto& is : H.issues) (is.state == "closed" ? closed : open).push_back(&is);
    for (auto* v : {&open, &closed})
        std::stable_sort(v->begin(), v->end(), [](const PlmIssueRow* a, const PlmIssueRow* b) {
            return wordIndex(kSeverityWords, a->severity, 1) >
                   wordIndex(kSeverityWords, b->severity, 1);
        });
    float chipCol = 0.0f;
    for (const auto& w : kSeverityWords) chipCol = std::max(chipCol, ImGui::CalcTextSize(w.label).x);
    chipCol += metrics::px(28);

    plmBoxBegin("##open_issues", "Open issues");
    if (open.empty())
        kit::dimText(closed.empty()
            ? "No problems reported. When something does not fit, breaks or looks wrong, "
              "describe it above so it is not forgotten."
            : "Every reported problem is resolved.");
    for (const auto* is : open) drawIssueLine(st, *is, chipCol);
    if (!closed.empty()) {
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        const std::string label = "Resolved (" + std::to_string(closed.size()) + ")###resolved";
        if (kit::disclosure(label.c_str()))
            for (const auto* is : closed) drawIssueLine(st, *is, chipCol);
    }
    plmBoxEnd();

    // Read-only issues of the connected GitHub repository; each can become a task here.
    if (!H.gitIssues.empty()) {
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
        plmBoxBegin("##github_issues", "From GitHub");
        for (const auto& gi : H.gitIssues) {
            ImGui::PushID(gi.number);
            int action = -1;
            const std::string num = "#" + std::to_string(gi.number);
            listRow(gi.title, gi.author.empty() ? "Reported on GitHub" : "Reported by " + gi.author,
                    num.c_str(), kit::Tone::Accent, chipCol, "Make a task", nullptr, false, &action);
            if (action == 0) planCall(st, "create", "task", {{"title", gi.title}});
            ImGui::PopID();
        }
        plmBoxEnd();
    }
}

// ---- milestones ------------------------------------------------------------------

void drawMilestoneCard(AppState& st, const PlmMilestoneRow& m) {
    auto& H = g_plmHub;
    const bool done = m.status == "done";
    int total = 0, finished = 0;
    for (const auto& t : H.allTasks)
        if (t.milestoneId == m.id) { ++total; finished += t.status == "done"; }

    ImGui::PushID(m.id.c_str());
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float pad = metrics::px(14), line = ImGui::GetTextLineHeight();
    const float w = ImGui::GetContentRegionAvail().x;
    const float titleH = metrics::px(22), h = pad * 2.0f + titleH + line * 2.0f + metrics::px(26);
    const ImVec2 mn = ImGui::GetCursorScreenPos(), mx(mn.x + w, mn.y + h);
    ImGui::SetNextItemAllowOverlap();
    const bool open = ImGui::InvisibleButton("##ms", ImVec2(w, h));
    cardFace(dl, mn, mx, ImGui::IsItemHovered());
    const ImVec2 after = ImGui::GetCursorScreenPos();

    const float r = metrics::px(17);
    const ImVec2 c(mn.x + pad + r, mn.y + pad + r);
    dl->AddCircleFilled(c, r, kit::toneU32(done ? kit::Tone::Ok : kit::Tone::Accent, 0.16f));
    plmDrawIcon(dl, done ? "ok_check" : "milestone_flag", c, metrics::px(18),
                kit::toneU32(done ? kit::Tone::Ok : kit::Tone::Accent));

    const char* act = done ? "Reopen" : "Mark complete";
    const float actW = plainButtonW(act);
    const float tx = c.x + r + metrics::px(12), tw = mx.x - pad - actW - metrics::px(10) - tx;
    float y = mn.y + pad;
    plmTextAt(dl, H.titleFont, ImVec2(tx, y), Palette::toU32(done ? palette.textDim : palette.text),
              m.title, tw);
    y += titleH + metrics::px(2);
    kit::Tone tone;
    const std::string due = done && !m.due.empty() ? "Complete, was due " + plmDay(m.due)
                          : done ? std::string("Complete") : dueWords(m, &tone);
    if (done) tone = kit::Tone::Ok;
    plmTextAt(dl, nullptr, ImVec2(tx, y), kit::toneU32(tone), due, tw);
    y += line + metrics::px(14);

    // Progress of the tasks that point at this milestone.
    const float barH = metrics::px(6), barR = barH * 0.5f;
    const std::string label = total == 0
        ? std::string(done ? "No tasks were linked."
                           : "No tasks yet. Open a task and choose this milestone.")
        : std::to_string(finished) + " of " + plmCount(total, "task done", "tasks done");
    if (total > 0) {
        const float labelW = ImGui::CalcTextSize(label.c_str()).x + metrics::px(12);
        const float bx1 = std::max(tx + metrics::px(40), mx.x - pad - labelW);
        const float by = y + (line - barH) * 0.5f;
        dl->AddRectFilled(ImVec2(tx, by), ImVec2(bx1, by + barH), Palette::toU32(palette.frameBgActive),
                          barR);
        if (finished > 0)
            dl->AddRectFilled(ImVec2(tx, by),
                              ImVec2(tx + (bx1 - tx) * finished / (float)total, by + barH),
                              kit::toneU32(finished == total ? kit::Tone::Ok : kit::Tone::Accent),
                              barR);
        dl->AddText(ImVec2(bx1 + metrics::px(12), y), Palette::toU32(palette.textDim), label.c_str());
    } else {
        plmTextAt(dl, nullptr, ImVec2(tx, y), Palette::toU32(palette.textDim), label,
                  mx.x - pad - tx);
    }

    ImGui::SetCursorScreenPos(ImVec2(mx.x - pad - actW, mn.y + pad));
    const bool toggled = kit::secondaryButton(act, !H.busy, nullptr, ImVec2(actW, 0));
    ImGui::SetCursorScreenPos(after);
    if (toggled) planCall(st, "update", "milestone", {{"status", done ? "open" : "done"}}, m.id);
    else if (open) editMilestone(m);
    ImGui::PopID();
}

void drawMilestones(AppState& st) {
    auto& H = g_plmHub;
    static char s_title[160] = {};
    static char s_due[32] = {};
    const float pickW = metrics::px(150);
    if (addRow("newms", "What do you want to reach?", "Add milestone", s_title, pickW,
               [&] { plmDatePicker("##due", s_due, sizeof(s_due)); })) {
        nlohmann::json d = {{"title", s_title}};
        if (s_due[0]) d["due"] = s_due;
        planCall(st, "create", "milestone", d);
        s_title[0] = '\0'; s_due[0] = '\0';
    }
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    if (H.milestones.empty()) {
        plmBoxBegin("##no_ms", "Set a first goal");
        kit::dimText("A milestone is a point worth reaching by a date, such as a first working "
                     "prototype. Tasks can point at it, and it shows how far along they are.");
        plmBoxEnd();
        return;
    }
    // Open ones first by date (undated last), then what has been reached.
    std::vector<const PlmMilestoneRow*> rows;
    for (const auto& m : H.milestones) rows.push_back(&m);
    std::stable_sort(rows.begin(), rows.end(), [](const PlmMilestoneRow* a, const PlmMilestoneRow* b) {
        const bool da = a->status == "done", db = b->status == "done";
        if (da != db) return db;
        if (a->due.empty() != b->due.empty()) return b->due.empty();
        return a->due < b->due;
    });
    for (const auto* m : rows) drawMilestoneCard(st, *m);
}

}  // namespace

void plmDrawPlanningPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsurePlanning(st);

    int openTasks = 0, openIssues = 0, openMilestones = 0;
    for (const auto& t : H.allTasks) openTasks += t.status != "done";
    for (const auto& i : H.issues) openIssues += i.state != "closed";
    for (const auto& m : H.milestones) openMilestones += m.status != "done";
    const auto counted = [](const char* label, int n) {
        return n > 0 ? std::string(label) + " (" + std::to_string(n) + ")" : std::string(label);
    };
    const std::string names[] = {counted("Tasks", openTasks), counted("Issues", openIssues),
                                 counted("Milestones", openMilestones)};
    const char* sections[] = {names[0].c_str(), names[1].c_str(), names[2].c_str()};
    static const char* kTips[] = {"Work to do, and how far along it is",
                                  "Problems found, and whether they are fixed",
                                  "Goals with a date"};
    kit::segmented("##planning_sections", sections, 3, &H.planningSection, 0.0f, kTips);
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    if (!H.planErr.empty()) plmError(H.planErr);
    if (H.planLoading && H.allTasks.empty() && H.issues.empty() && H.milestones.empty()) {
        plmSpinner("Reading the plan");
        return;
    }
    if (H.planningSection == 1) drawIssues(st);
    else if (H.planningSection == 2) drawMilestones(st);
    else drawTasks(st);
    drawPlanEditor(st);
}

void plmSelectPlanningSection(int section) {
    g_plmHub.planningSection = std::clamp(section, 0, 2);
}

// Preserve the existing issue shortcut while sharing Planning's actions and confirmations.
void plmDrawIssuesPage(AppState& st) {
    g_plmHub.page = PlmPage::Planning;
    g_plmHub.planningSection = 1;
    plmDrawPlanningPage(st);
}

// ---- Git tab ------------------------------------------------------------------
//
// A real git / GitHub client (unlike the vault pages, git vocabulary is
// deliberate here). Big code/files panel top-left (~2/3 x 2/3), a right column
// of GitHub panels, and a bottom band with changes + commit + history.

// Run a git mutation RPC, then refresh + toast. Bumps generation on success.
static void gitCall(AppState& st, const char* method, nlohmann::json extra,
                    std::string okMsg) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true;
    nlohmann::json p = pathParam(st);
    if (extra.is_object())
        for (auto it = extra.begin(); it != extra.end(); ++it) p[it.key()] = it.value();
    st.rpc.call(method, p, [&st, okMsg](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string h;
        if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
        if (!okMsg.empty()) st.toast(ui::ToastLevel::Success, okMsg);
        plmInvalidate();
    });
}

// Load one tracked file's committed content into the code viewer.
static void gitOpenFile(AppState& st, const std::string& file) {
    auto& H = g_plmHub;
    H.gitSelectedFile = file;
    H.gitFileContent = "(loading…)";
    nlohmann::json p = pathParam(st);
    p["file"] = file;
    st.rpc.call("git_show", p, [](const core::RpcResult& r) {
        auto& H = g_plmHub;
        std::string h;
        if (!plmOk(r, h)) { H.gitFileContent = "(could not read file: " + h + ")"; return; }
        H.gitFileContent = r.result.value("content", std::string());
        H.gitFileTruncated = r.result.value("truncated", false);
    });
}

void plmDrawGitPage(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    const float gap = 8.0f * S;
    plmEnsureGit(st);

    dimText("Git manages code separately from project checkpoints.");
    // Degraded states: no git binary, or not a repo yet.
    if (H.gitMissing) {
        plmEmptyState("[ x ]", "Git was not found on this computer",
                      chudware::platform::toolNotReady("Git", "Install git to track this project's code here.").c_str());
        return;
    }
    if (!H.gitIsRepo && !H.gitLoading) {
        plmEmptyState("[ + ]", "Not a git repository",
                      "This folder isn't tracked by git yet.");
        const float bw = 220 * S;
        ImGui::SetCursorPosX((ImGui::GetContentRegionAvail().x - bw) * 0.5f);
        if (!H.busy && plmGlassButton("##gitinit", "Initialize repository", "git", true, bw))
            gitCall(st, "git_init", nullptr, "Initialized a git repository");
        return;
    }

    // Outer breathing room against the page's own edges — the fill-width/height
    // panels below butt up against these on all four sides, which is what makes
    // them read as flush-against-the-window instead of properly inset.
    const float pageL = 6 * S, pageR = 6 * S, pageT = 6 * S, pageB = 6 * S;
    ImGui::Dummy(ImVec2(0, pageT));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pageL);
    const ImVec2 avail0 = ImGui::GetContentRegionAvail();
    const ImVec2 avail  = ImVec2(avail0.x - pageR, avail0.y - pageB);
    const float topH    = std::max(285 * S, avail.y * 0.62f);                 // main band = top ~2/3
    const float bottomH = std::max(230 * S, avail.y - topH - gap);            // changes + history
    // Right (Repository / Pull requests) column: ~28% of the page, but never so
    // narrow that each repository fact has to wrap mid-phrase (it only gets a DPI-
    // scaled floor), and never more than 40% so the code browser keeps the lead.
    const float sideW   = std::min(std::max(avail.x * 0.28f, 240.0f * S), avail.x * 0.40f);
    const float mainW   = avail.x - sideW - gap;           // code panel = the rest

    // Fixed-height frosted-glass panel (unlike plmPanelBegin's AutoResizeY, so fill-
    // height scroll children inside — History, the code viewer — actually get height).
    // Outer panels never scroll — they scale to their given size. Only the inner
    // content views (file list, code, branch/PR lists, changes, history log) carry
    // scrollbars for their overflow.
    auto gpanel = [&](const char* id, const char* title, const char* icon, ImVec2 sz) {
        ui::pushGlassChildStyle(10.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(13 * S, 6 * S));
        ImGui::BeginChild(id, sz, ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (title) { plmSectionHeader(title, icon); ImGui::Dummy(ImVec2(0, 1 * S)); }
    };
    auto gpanelEnd = [&]() {
        ImGui::EndChild();
        ImGui::PopStyleVar();       // WindowPadding
        ui::popGlassChildStyle();
    };

    // ---- top band: code browser (left 2/3) + GitHub column (right 1/3) --------
    const ImVec2 bandTop = ImGui::GetCursorScreenPos();  // top-left of the whole top band
    gpanel("##git_main", nullptr, nullptr, ImVec2(mainW, topH));  // no title — stretches to top
    {
        const float innerH  = ImGui::GetContentRegionAvail().y;
        const float listW   = ImGui::GetContentRegionAvail().x * 0.36f;
        const ImVec2 panelTop = ImGui::GetCursorScreenPos();  // top of the file-explorer column

        // Icon+"Code" header above the file tree — the same left-aligned
        // plmSectionHeader every other Git panel (Repository, Pull requests,
        // Changes, History) opens with, plus the same 1dp gap gpanel leaves.
        plmSectionHeader("Code", "body_folder");
        ImGui::Dummy(ImVec2(0, 1 * S));

        // File/folder tree: a real explorer with folder + file icons and glass row
        // pills. Built fresh each frame from the flat tracked-file list. It takes
        // whatever column height the header left.
        const float headerH = ImGui::GetCursorScreenPos().y - panelTop.y;
        ui::pushGlassChildStyle(8.0f);
        ImGui::BeginChild("##git_files", ImVec2(listW, std::max(1.0f, innerH - headerH)),
                          ImGuiChildFlags_Borders);
        ui::popGlassChildStyle();
        if (H.gitTree.empty()) {
            dimText(H.gitDetailsLoading ? "Loading\xe2\x80\xa6" : "No tracked files yet.");
        } else {
            struct Node { std::map<std::string, Node> dirs; std::vector<std::string> files; };
            static Node root;
            static unsigned long long treeRevision = 0;
            if (treeRevision != H.gitTreeRevision) {
                root = Node{};
                for (const auto& path : H.gitTree) {
                    Node* cur = &root;
                    size_t start = 0;
                    for (;;) {
                        size_t slash = path.find('/', start);
                        if (slash == std::string::npos) { cur->files.push_back(path.substr(start)); break; }
                        cur = &cur->dirs[path.substr(start, slash - start)];
                        start = slash + 1;
                    }
                }
                treeRevision = H.gitTreeRevision;
            }
            static std::set<std::string> s_open;   // expanded folders (full path + '/')
            // Folders and files each carry one consistent hue — folders yellow-green,
            // files blue — so the two kinds read apart at a glance (both icon and row
            // wash). Icons still shrink with nesting depth so depth stays legible.
            static const float kFolderCol[4] = {0.560f, 0.780f, 0.360f, 1.0f}; // yellow-green
            static const float kFileCol[4]   = {0.380f, 0.600f, 0.980f, 1.0f}; // blue
            auto iconSzForDepth = [&](int depth) {
                return std::max(9.0f * S, 15.0f * S - depth * 1.6f * S);
            };
            std::function<void(const Node&, const std::string&, int)> draw =
                [&](const Node& n, const std::string& prefix, int depth) {
                for (const auto& kv : n.dirs) {
                    const std::string full = prefix + kv.first + "/";
                    bool open = s_open.count(full) > 0;
                    ImGui::PushID(full.c_str());
                    const float rowH = ImGui::GetTextLineHeight() + 6 * S;
                    const float w = ImGui::GetContentRegionAvail().x;
                    ImVec2 p0 = ImGui::GetCursorScreenPos();
                    if (ImGui::InvisibleButton("##d", ImVec2(w, rowH))) {
                        if (open) s_open.erase(full); else s_open.insert(full);
                        open = !open;
                    }
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    // Each row's pill starts at its own indent so the wash steps
                    // inward with nesting — depth reads at a glance instead of every
                    // background spanning the full column width. Folders keep the
                    // accent wash; it darkens on hover.
                    const float indent = depth * 13 * S;
                    ui::glassCardWash(dl, ImVec2(p0.x + indent, p0.y), ImVec2(p0.x + w, p0.y + rowH), 5 * S,
                                      kFolderCol, ImGui::IsItemHovered() ? 0.26f : 0.13f, 0.3f);
                    float x = p0.x + indent + 4 * S;
                    const float cy = p0.y + rowH * 0.5f;
                    const ImU32 chev = Palette::toU32(palette.textDim);
                    ui::chevron(dl, ImVec2(x + 3 * S, cy), 3.5f * S, open ? IM_PI * 0.5f : 0.0f, chev);
                    x += 11 * S;
                    // Icon centered horizontally and vertically in its box; size and
                    // color both step with nesting depth.
                    const float iconSz = iconSzForDepth(depth);
                    ui::drawIconGlass(dl, "body_folder", ImVec2(x + iconSz * 0.5f, cy), iconSz, Palette::toU32(kFolderCol), 0);
                    x += iconSz + 8 * S;
                    dl->AddText(ImVec2(x, p0.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f), Palette::toU32(palette.text), kv.first.c_str());
                    ImGui::PopID();
                    if (open) draw(kv.second, full, depth + 1);
                }
                for (const auto& name : n.files) {
                    const std::string full = prefix + name;
                    const bool sel = (H.gitSelectedFile == full);
                    ImGui::PushID(full.c_str());
                    const float rowH = ImGui::GetTextLineHeight() + 6 * S;
                    const float w = ImGui::GetContentRegionAvail().x;
                    ImVec2 p0 = ImGui::GetCursorScreenPos();
                    if (ImGui::InvisibleButton("##f", ImVec2(w, rowH))) gitOpenFile(st, full);
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    // Files sit one gutter further in than their folder (past the
                    // chevron), so their pill is inset further still — the hierarchy
                    // is legible from the backgrounds alone. Files carry the blue wash
                    // (vs folders' yellow-green); selected files go accent.
                    const float fa = sel ? 0.38f : (ImGui::IsItemHovered() ? 0.26f : 0.14f);
                    const float indent = depth * 13 * S + 11 * S;  // align past the chevron gutter
                    ui::glassCardWash(dl, ImVec2(p0.x + indent, p0.y), ImVec2(p0.x + w, p0.y + rowH), 5 * S,
                                      sel ? palette.accent : kFileCol, fa, 0.3f);
                    float x = p0.x + indent + 4 * S;
                    const float iconSz = iconSzForDepth(depth);
                    const ImU32 ic = sel ? Palette::toU32(palette.accent) : Palette::toU32(kFileCol);
                    // Icon centered horizontally and vertically in its box; size and
                    // color both step with nesting depth (selected files stay accent).
                    ui::drawIconGlass(dl, "new_doc", ImVec2(x + iconSz * 0.5f, p0.y + rowH * 0.5f), iconSz, ic, 0);
                    x += iconSz + 8 * S;
                    dl->AddText(ImVec2(x, p0.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                                sel ? Palette::toU32(palette.text) : Palette::toU32(palette.textDim), name.c_str());
                    ImGui::PopID();
                }
            };
            draw(root, "", 0);
            // Auto-open the first README if nothing is selected yet
            if (H.gitSelectedFile.empty()) {
                for (const auto& name : root.files) {
                    if (name.find("README") == 0 || name.find("readme") == 0) {
                        gitOpenFile(st, name);
                        break;
                    }
                }
            }
        }
        ImGui::EndChild();

        // File content viewer — spans the full column height (from the top of the
        // file explorer down to its bottom), not just alongside the tree below the
        // "Code" header, so top/bottom padding match.
        ImGui::SetCursorScreenPos(ImVec2(panelTop.x + listW + gap, panelTop.y));
        ui::pushGlassChildStyle(8.0f);
        ImGui::BeginChild("##git_code", ImVec2(0, innerH), ImGuiChildFlags_Borders,
                          ImGuiWindowFlags_HorizontalScrollbar);
        ui::popGlassChildStyle();
        if (H.gitSelectedFile.empty()) {
            dimText("Select a file to view its contents.");
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(palette.accent[0],
                palette.accent[1], palette.accent[2], 1.0f));
            ImGui::TextUnformatted(H.gitSelectedFile.c_str());
            ImGui::PopStyleColor();
            if (H.gitFileTruncated) { ImGui::SameLine(); dimText("(truncated)"); }
            ImGui::Separator();
            ImGui::TextUnformatted(H.gitFileContent.c_str());
        }
        ImGui::EndChild();
    }
    gpanelEnd();

    // ---- right column: Repository / Pull requests ----------------------------
    // One column host, exactly the band's height, holding both panels. When they
    // fit, Pull requests stretches so its bottom border lands on the Code box's
    // bottom border; when the Repository facts are tall (narrow column, large UI
    // scale) Pull requests keeps a floor of a header + a few rows and the column
    // scrolls instead of shrinking that panel until its content is cut mid-line.
    const float rightX  = bandTop.x + mainW + gap;
    const float repoPad = 4 * S;

    ImGui::SetCursorScreenPos(ImVec2(rightX, bandTop.y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::BeginChild("##git_side", ImVec2(sideW, topH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    const float colTop = ImGui::GetCursorScreenPos().y;
    const float colX   = ImGui::GetCursorScreenPos().x;

    // Repository — drawn inline (tighter padding + shorter header than gpanel), and
    // AutoResizeY so it fits its content exactly; auto-height can't clip regardless
    // of how the facts wrap. Each fact is a pair shown on one line when it fits and
    // split at its own seam otherwise, so nothing breaks mid-phrase ("7 in / the
    // last 24h").
    auto factLine = [&](const std::string& a, const std::string& b, const char* sep) {
        const std::string joined = a + sep + b;
        if (ImGui::CalcTextSize(joined.c_str()).x <= ImGui::GetContentRegionAvail().x) {
            dimText("%s", joined.c_str());
        } else {
            dimText("%s", a.c_str());
            dimText("%s", b.c_str());
        }
    };
    ui::pushGlassChildStyle(10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(13 * S, repoPad));
    ImGui::BeginChild("##git_repo", ImVec2(0, 0),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    plmSectionHeader("Repository", "git");
    ImGui::Dummy(ImVec2(0, 2 * S));
    if (!H.gitBranch.empty()) {
        ImGui::AlignTextToFramePadding();
        dimText("On");
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(palette.accent[0],
            palette.accent[1], palette.accent[2], 1.0f));
        ImGui::TextUnformatted(H.gitBranch.c_str());
        ImGui::PopStyleColor();
    }
    const char* kDot = "  \xc2\xb7  ";
    if (!H.gitUpstream.empty())
        factLine(H.gitUpstream,
                 std::to_string(H.gitAhead) + " ahead, " + std::to_string(H.gitBehind) + " behind",
                 kDot);
    if (!H.ghRepoName.empty()) {
        const std::string repo = H.ghRepoOwner + "/" + H.ghRepoName;
        if (H.ghRepoVis.empty()) dimText("%s", repo.c_str());
        else                     factLine(repo, "(" + H.ghRepoVis + ")", "  ");
    }
    factLine(std::to_string(H.gitTotalCommits) + " commits",
             std::to_string(H.gitCommits24h) + " in the last 24h", kDot);
    ImGui::Dummy(ImVec2(0, 3 * S));
    if (H.ghAuthed) {
        factLine("Signed in as", H.ghUser, " ");
    } else {
        if (!H.busy && plmGlassButton("##ghsignin", "Sign in with GitHub", "team", true))
            st.rpc.call("git_gh_auth_login", pathParam(st),
                        [&st](const core::RpcResult& r) {
                std::string h;
                if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
                g_plmHub.ghLoginCode = r.result.value("code", std::string());
                g_plmHub.ghLoginUrl  = r.result.value("url", std::string());
                st.toast(ui::ToastLevel::Info, "Opening your browser to sign in\xe2\x80\xa6");
            });
        if (!H.ghLoginCode.empty()) {
            ImGui::TextUnformatted(H.ghLoginCode.c_str());
            dimText("%s", H.ghLoginUrl.c_str());
        }
    }
    ImGui::EndChild();
    const float repoBottom = ImGui::GetItemRectMax().y;  // actual auto-sized bottom
    ImGui::PopStyleVar();       // WindowPadding
    ui::popGlassChildStyle();

    // Pull requests — directly under the auto-sized Repository box, filling the
    // rest of the band (flush with the Code box bottom) but never shorter than its
    // header plus a few list rows. (GitHub issues live on the Planning tab.)
    const float prTop = repoBottom + gap;
    const float prMin = ImGui::GetFrameHeightWithSpacing() * 2.0f +
                        ImGui::GetTextLineHeightWithSpacing() * 3.0f;
    const float prH   = std::max((colTop + topH) - prTop, prMin);
    ImGui::SetCursorScreenPos(ImVec2(colX, prTop));
    gpanel("##git_prs", "Pull requests", "plan_board", ImVec2(0, prH));
    ImGui::BeginChild("##git_prlist", ImVec2(0, 0), ImGuiChildFlags_None);
    if (H.gitPrs.empty()) dimText(H.ghAuthed ? "No open pull requests." : "Sign in to see pull requests.");
    for (const auto& pr : H.gitPrs) dimText("#%d  %s", pr.number, pr.title.c_str());
    ImGui::EndChild();
    gpanelEnd();
    ImGui::EndChild();  // ##git_side

    // Return the cursor to the band's bottom-left so the bottom band flows below.
    ImGui::SetCursorScreenPos(ImVec2(bandTop.x, bandTop.y + topH));
    ImGui::Dummy(ImVec2(0, gap));

    // ---- bottom band: Changes + commit (left) | History (right) ---------------
    // Re-apply the page's left inset — the bottom band starts a fresh line, whose
    // cursor resets to x=0, so without this the Changes panel's left edge sits
    // pageL short of the Code box above it instead of flush under it.
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pageL);
    const float halfW = avail.x < 810 * S ? avail.x : (avail.x - gap) * 0.5f;
    gpanel("##git_changes", "Changes", "activity", ImVec2(halfW, bottomH));
    {
        // Reserve the commit box + button row at the bottom; the change list fills
        // the rest and scrolls.
        const float commitH = ImGui::GetFrameHeight() * 2 + 14 * S;
        const float listH = std::max(30.0f * S, ImGui::GetContentRegionAvail().y - commitH);
        ImGui::BeginChild("##git_changed", ImVec2(0, listH), ImGuiChildFlags_None);
        if (H.gitClean) {
            dimText("Working tree clean — nothing to commit.");
        } else {
            for (const auto& f : H.gitFiles) {
                ImGui::PushID(f.path.c_str());
                bool staged = f.staged;
                if (ImGui::Checkbox("##stage", &staged))
                    gitCall(st, staged ? "git_stage" : "git_unstage",
                            {{"files", nlohmann::json::array({f.path})}}, "");
                ImGui::SameLine();
                const float* col = f.untracked ? palette.accent
                                 : f.staged ? palette.statusOk : palette.statusWarn;
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(col[0], col[1], col[2], 0.95f));
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(f.untracked ? "A" : f.staged ? "M" : "M");
                ImGui::PopStyleColor();
                ImGui::SameLine();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(f.path.c_str());
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##commitmsg", "commit message\xe2\x80\xa6",
                                 H.gitCommitMsg, sizeof(H.gitCommitMsg));
        ImGui::Dummy(ImVec2(0, 2 * S));
        if (!H.busy && plmGlassButton("##commit", "Commit", "save", true)) {
            if (H.gitCommitMsg[0]) {
                gitCall(st, "git_commit",
                        {{"message", std::string(H.gitCommitMsg)}, {"stage_all", false}},
                        "Committed");
                H.gitCommitMsg[0] = '\0';
            } else {
                st.toast(ui::ToastLevel::Error, "Enter a commit message first");
            }
        }
        ImGui::SameLine();
        if (plmConfirmAction("push", "Push...", "Send commits from this branch to the remote repository?", "Push"))
            gitCall(st, "git_push", {{"set_upstream", H.gitUpstream.empty()}}, "Pushed");
        ImGui::SameLine();
        if (plmConfirmAction("pull", "Pull...", "Apply incoming changes to the current branch?", "Pull"))
            gitCall(st, "git_pull", nullptr, "Pulled");
        ImGui::SameLine();
        if (!H.busy && plmGlassButton("##fetch", "Fetch", nullptr))
            gitCall(st, "git_fetch", nullptr, "Fetched");
        kit::itemTooltip("Download updates without changing working files.");
    }
    gpanelEnd();

    if (avail.x >= 810 * S) ImGui::SameLine(0, gap);

    gpanel("##git_hist", "History", "history", ImVec2(avail.x < 810 * S ? avail.x : avail.x - halfW - gap, bottomH));
    {
        ImGui::BeginChild("##git_log", ImVec2(0, 0), ImGuiChildFlags_None);
        if (H.gitLog.empty()) dimText(H.gitLoading ? "Loading\xe2\x80\xa6" : "No commits yet.");
        for (const auto& c : H.gitLog) {
            ImGui::PushID(c.hash.c_str());
            plmCardBegin("##gc", false, 9.0f, 5.0f, palette.accent, 0.13f);
            plmItemTitle(c.subject);          // wraps long commit subjects
            dimText("%s  \xc2\xb7  %s  \xc2\xb7  %s", c.hash.c_str(),
                    c.author.c_str(), c.date.c_str());
            plmCardEnd();
            ImGui::PopID();
        }
        ImGui::EndChild();
    }
    gpanelEnd();
}

}  // namespace ui
