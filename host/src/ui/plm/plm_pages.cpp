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

// The page's main action, at the size of the plain buttons beside it. Pop three colors.
void accentButtonColors() {
    const ImVec4 fill(palette.accent[0], palette.accent[1], palette.accent[2], 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, fill);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
        ImVec4(palette.accentDim[0], palette.accentDim[1], palette.accentDim[2], 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ui::maxContrastTextOn(fill));
}

// ---- card tint by category (priority / severity / status) ---------------------
// Each list card gets a translucent liquid-glass background tinted by the item's
// standing. Only tasks/open-tasks have a real "priority"; the other lists map to
// their natural status colour (severity, lifecycle, scope), which reads the same.
// blue / yellow / red — low / med / high, per the agreed mapping (not the
// generic accent/dim/warn scheme used elsewhere in the hub).
const float kPriorityLow[4] = {0.420f, 0.620f, 0.960f, 1.0f};
const float* plmTintPriority(const std::string& pr) {
    if (pr == "p0" || pr == "p1") return palette.statusErr;  // critical / high -> red
    if (pr == "p3") return kPriorityLow;                     // low -> blue
    return palette.statusWarn;                                // p2 / med / default -> yellow
}
const float* plmTintSeverity(const std::string& sev) {
    if (sev == "critical" || sev == "high") return palette.statusErr;
    if (sev == "med") return palette.statusWarn;
    if (sev == "low") return palette.accentDim;
    return palette.textDim;
}
// p0 highest → smallest rank (sorts first). Unknown → med.
int plmPriorityRank(const std::string& pr) {
    if (pr == "p0") return 0; if (pr == "p1") return 1;
    if (pr == "p3") return 3; return 2;
}
int plmSeverityRank(const std::string& sev) {
    if (sev == "critical") return 0; if (sev == "high") return 1;
    if (sev == "med") return 2; return 3;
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

// A discrete frosted-glass section box. Content drawn between Begin/End sits inside
// a rounded translucent panel with even internal padding and an optional icon+title
// header — so each settings/planning group reads as its own card instead of a wall
// of left-hugging text. Auto-height; pass width for side-by-side panels (0 = fill).
// Callers add vertical spacing between stacked panels themselves.
void plmPanelBegin(const char* id, const char* title, const char* icon = nullptr,
                   float width = 0.0f) {
    const float S = ui::uiScale;
    ui::pushGlassChildStyle(11.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * S, 11 * S));
    ImGui::BeginChild(id, ImVec2(width, 0),
                      ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_Borders);
    if (title && title[0]) {
        // Icon centred on the SAME frame height the title is aligned to, so the
        // glyph and text share a baseline instead of the icon floating high.
        const float h = ImGui::GetFrameHeight();
        if (icon && icon[0]) {
            ImVec2 c = ImGui::GetCursorScreenPos();
            const float isz = 17 * S;
            ui::drawIconGlass(ImGui::GetWindowDrawList(), icon,
                              ImVec2(c.x + isz * 0.5f, c.y + h * 0.5f), isz,
                              Palette::toU32(palette.accent), 0);
            ImGui::Dummy(ImVec2(isz + 9 * S, h));
            ImGui::SameLine();
        }
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 1.0f));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 1 * S));  // sit the title close to its content
    }
}

void plmPanelEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar();      // WindowPadding
    ui::popGlassChildStyle();
}

void severityBadge(const std::string& sev) {
    ui::kit::Tone tone = ui::kit::Tone::Neutral;
    if (sev == "critical" || sev == "high") tone = ui::kit::Tone::Err;
    else if (sev == "med") tone = ui::kit::Tone::Warn;
    else if (sev == "low") tone = ui::kit::Tone::Info;
    ui::kit::chip(sev.empty() ? "med" : sev.c_str(), tone);
}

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

// The type filter. Documents is everything that is neither a design nor code, so no file is
// ever hidden from all three.
enum FilesFilter { kFilesAll, kFilesDesigns, kFilesDocuments, kFilesCode };
// Column order of the list, and the order the Sort menu of the picture view offers.
enum FilesSort { kSortName, kSortType, kSortStatus, kSortChanged };

bool passesFilter(const PlmItemRow& it, int f) {
    const bool design = it.kind == "part" || it.kind == "assembly" || it.kind == "drawing" ||
                        it.kind == "ecad" || it.kind == "cam";
    const bool code = it.docType == "software" || it.docType == "linked_repo";
    if (f == kFilesDesigns) return design;
    if (f == kFilesCode) return code;
    if (f == kFilesDocuments) return !design && !code;
    return true;
}

std::string lowered(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

// "Changed", "New" or "Missing" against the last recorded version; "" when nothing differs.
const char* changeText(const PlmItemRow& it) {
    if (it.change == "D") return "Missing";
    if (it.change == "A" || it.change == "U") return "New";
    return it.dirty || it.change == "M" ? "Changed" : "";
}

std::string folderOf(const std::string& path) {
    const size_t cut = path.find_last_of('/');
    return cut == std::string::npos ? std::string() : path.substr(0, cut);
}

void doTrack(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy || !H.trackPath[0]) return;
    H.busy = true;
    nlohmann::json p = pathParam(st);
    p["file_path"] = H.trackPath;
    H.trackPath[0] = '\0';
    st.rpc.call("plm_item_add", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        std::string hint;
        if (!plmOk(r, hint)) { st.toast(ui::ToastLevel::Error, hint); return; }
        st.toast(ui::ToastLevel::Success, "Tracking new file");
        plmInvalidate();
    });
}

void doLink(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy || !H.linkUrl[0]) return;
    H.busy = true;
    nlohmann::json p = pathParam(st);
    p["url"] = H.linkUrl;
    p["name"] = H.linkName[0] ? H.linkName : "Linked repo";
    if (H.linkCheckout[0]) p["checkout_path"] = H.linkCheckout;  // local clone for pinning
    st.rpc.call("plm_link_repo", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        std::string hint;
        if (!plmOk(r, hint)) { st.toast(ui::ToastLevel::Error, hint); return; }
        H.linkUrl[0] = '\0'; H.linkName[0] = '\0'; H.linkCheckout[0] = '\0';
        st.toast(ui::ToastLevel::Success, "Linked code repository");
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
        H.selectedItem.clear();
        st.toast(ui::ToastLevel::Info, "Stopped tracking");
        plmInvalidate();
    });
}

void showItemHistory(const std::string& itemId) {
    auto& H = g_plmHub;
    H.histItemFilter = itemId;
    H.histAuthorFilter.clear();
    H.histScope = H.histActor = 0;
    H.histGen = -1;
    H.selectedEntry.clear();
    H.page = PlmPage::History;
}

// "Add files": the one primary button, with the three ways to add something behind it.
void drawAddMenu(AppState& st, float w) {
    auto& H = g_plmHub;
    if (kit::primaryButton("Add files", !H.busy, "Working on the last change", ImVec2(w, 0)))
        ImGui::OpenPopup("##add_menu");
    bool openLink = false;
    ui::pushContextMenuStyle();
    if (ImGui::BeginPopup("##add_menu")) {
        if (ImGui::MenuItem("Add file...")) {
            storeProjectRelative(st, ui::openFileDialog(
                "All files (*.*)\0*.*\0Documents (*.pdf *.docx *.xlsx)\0*.pdf;*.docx;*.xlsx\0"),
                H.trackPath, sizeof(H.trackPath));
            doTrack(st);
        }
        if (ImGui::MenuItem("Add folder...")) {
            storeProjectRelative(st, ui::openFolderDialog(), H.trackPath, sizeof(H.trackPath));
            doTrack(st);
        }
        openLink = ImGui::MenuItem("Link a code repository...");
        ImGui::EndPopup();
    }
    ui::popContextMenuStyle();
    if (openLink) ImGui::OpenPopup("##link_repo");
    if (ImGui::BeginPopup("##link_repo")) {
        const float formW = metrics::px(340);
        ImGui::PushFont(H.titleFont);
        ImGui::TextUnformatted("Link a code repository");
        ImGui::PopFont();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + formW);
        dimText("Its code stays where it is. The project remembers which version belongs to it.");
        ImGui::PopTextWrapPos();
        kit::gapRow();
        ImGui::SetNextItemWidth(formW);
        ImGui::InputTextWithHint("##linkurl", "https://github.com/owner/repo",
                                 H.linkUrl, sizeof(H.linkUrl));
        ImGui::SetNextItemWidth(formW);
        ImGui::InputTextWithHint("##linkname", "Name (optional)", H.linkName, sizeof(H.linkName));
        // The local copy is any folder on this computer, so it is stored as picked.
        if (kit::secondaryButton("Choose local copy...")) {
            const std::string abs = ui::openFolderDialog();
            if (!abs.empty())
                std::snprintf(H.linkCheckout, sizeof(H.linkCheckout), "%s", abs.c_str());
        }
        if (H.linkCheckout[0]) kit::dimText(kit::elide(H.linkCheckout, formW).c_str());
        kit::gapRow();
        if (kit::primaryButton("Link repository", H.linkUrl[0] && !H.busy,
                               "Enter the repository's address first")) {
            doLink(st);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

// Search, type, List or Pictures, and Add files, on one row while it fits.
void drawFilesToolbar(AppState& st) {
    auto& H = g_plmHub;
    static const char* const kTypes[] = {"All", "Designs", "Documents", "Code"};
    static const char* const kViews[] = {"List", "Pictures"};
    static const char* const kSorts[] = {"Name", "Type", "Status", "Changed first"};
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const auto segW = [](const char* widest, int n) {
        return (ImGui::CalcTextSize(widest).x + kit::padX() * 2.0f) * (float)n;
    };
    const float typesW = segW("Documents", 4), viewsW = segW("Pictures", 2);
    const float sortW = H.filesPictures ? metrics::px(130) : 0.0f;
    const float addW = ImGui::CalcTextSize("Add files").x + kit::padX() * 2.0f + metrics::px(12);
    const float avail = ImGui::GetContentRegionAvail().x;
    const float rest = typesW + viewsW + gap * 2.0f + (sortW > 0.0f ? sortW + gap : 0.0f);
    const bool oneRow = avail - rest - addW - gap >= metrics::px(140);

    ImGui::SetNextItemWidth(avail - addW - gap - (oneRow ? rest : 0.0f));
    ImGui::InputTextWithHint("##find_file", "Search files", H.filesQuery, sizeof(H.filesQuery));
    const auto filters = [&] {
        if (oneRow || avail >= rest) kit::segmented("types", kTypes, 4, &H.kindFilter, typesW);
        else kit::enumCombo("types", &H.kindFilter, kTypes, 4, metrics::px(130));
        ImGui::SameLine();
        int view = H.filesPictures ? 1 : 0;
        if (kit::segmented("view", kViews, 2, &view, viewsW)) H.filesPictures = view == 1;
        if (sortW > 0.0f) {
            ImGui::SameLine();
            if (kit::enumCombo("sort", &H.sortMode, kSorts, 4, sortW)) H.filesSortDesc = false;
        }
    };
    ImGui::SameLine();
    if (oneRow) { filters(); ImGui::SameLine(); }
    drawAddMenu(st, addW);
    if (!oneRow) filters();
}

// Designs lying in the folder that the project does not record yet.
void drawUntracked(AppState& st) {
    auto& H = g_plmHub;
    if (H.untracked.empty()) return;
    const std::string label = plmCount((int)H.untracked.size(), "design in this folder is",
                                       "designs in this folder are") +
                              " not tracked yet###untracked";
    if (!kit::disclosure(label.c_str())) return;
    const float rowH = ImGui::GetFrameHeightWithSpacing();
    const float h = rowH * std::min<float>((float)H.untracked.size(), 4.0f);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##untracked", ImVec2(0, h));
    ImGui::PopStyleColor();
    const float btnW = ImGui::CalcTextSize("Track").x + kit::padX() * 2.0f + metrics::px(4);
    ImGuiListClipper clip;
    clip.Begin((int)H.untracked.size(), rowH);
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; ++i) {
            const std::string& path = H.untracked[(size_t)i].path;
            ImGui::PushID(path.c_str());
            const float w = ImGui::GetContentRegionAvail().x;
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(
                kit::elide(path.c_str(), w - btnW - metrics::px(16)).c_str());
            ImGui::SameLine(w - btnW);
            if (kit::secondaryButton("Track", !H.busy, nullptr, ImVec2(btnW, 0))) {
                std::snprintf(H.trackPath, sizeof(H.trackPath), "%s", path.c_str());
                doTrack(st);
            }
            ImGui::PopID();
        }
    ImGui::EndChild();
    kit::gapRow();
}

// Set when the selection came from somewhere other than its own row, so the row may be out of
// sight; the list or picture grid that draws next brings it into view.
bool s_showSelected = false;

void showSelected(float rowH, int perRow) {
    if (!s_showSelected) return;
    s_showSelected = false;
    auto& H = g_plmHub;
    for (size_t i = 0; i < H.filesView.size(); ++i)
        if (H.items[H.filesView[i]].itemId == H.selectedItem) {
            const float y = (float)((int)i / perRow) * rowH, room = ImGui::GetWindowHeight();
            if (y < ImGui::GetScrollY() || y + rowH * 2.0f > ImGui::GetScrollY() + room)
                ImGui::SetScrollY(std::max(0.0f, y - (room - rowH) * 0.5f));
        }
}

// Rebuild the filtered, sorted view only when the rows or a control changed.
void refreshFilesView() {
    auto& H = g_plmHub;
    const std::string query = lowered(H.filesQuery);
    if (H.filesViewRevision == H.itemsRevision && H.filesViewFilter == H.kindFilter &&
        H.filesViewSort == H.sortMode && H.filesViewDesc == H.filesSortDesc &&
        H.filesViewQuery == query)
        return;
    auto& view = H.filesView;
    view.clear();
    for (size_t i = 0; i < H.items.size(); ++i) {
        const PlmItemRow& it = H.items[i];
        if (!passesFilter(it, H.kindFilter)) continue;
        if (!query.empty() && lowered(it.path).find(query) == std::string::npos &&
            lowered(it.partNumber).find(query) == std::string::npos &&
            lowered(plmKindName(it.docType, it.kind)).find(query) == std::string::npos)
            continue;
        view.push_back(i);
    }
    std::vector<std::string> names(H.items.size()), keys(H.items.size());
    for (size_t i : view) {
        const PlmItemRow& it = H.items[i];
        names[i] = lowered(plmItemName(it.path));
        if (H.sortMode == kSortType) keys[i] = plmKindName(it.docType, it.kind);
        else if (H.sortMode == kSortStatus) keys[i] = plmStatusText(it);
        else if (H.sortMode == kSortChanged) keys[i] = changeText(it)[0] ? "0" : "1";
    }
    std::stable_sort(view.begin(), view.end(), [&](size_t a, size_t b) {
        if (keys[a] != keys[b]) return H.filesSortDesc ? keys[b] < keys[a] : keys[a] < keys[b];
        // Rows that tie keep their names in reading order, whichever way the column runs.
        const bool flip = H.filesSortDesc && H.sortMode == kSortName;
        return flip ? names[b] < names[a] : names[a] < names[b];
    });
    H.filesViewRevision = H.itemsRevision;
    H.filesViewFilter = H.kindFilter;
    H.filesViewSort = H.sortMode;
    H.filesViewDesc = H.filesSortDesc;
    H.filesViewQuery = query;
}

// A dot and a word, so the state never rests on color alone.
void changeMarker(ImDrawList* dl, ImVec2 pos, const PlmItemRow& it, float maxW) {
    const char* text = changeText(it);
    if (!text[0]) return;
    const float r = metrics::px(4), lineH = ImGui::GetTextLineHeight();
    const float* role = it.change == "D" ? palette.statusErr : palette.statusWarn;
    dl->AddCircleFilled(ImVec2(pos.x + r, pos.y + lineH * 0.5f), r, Palette::toU32(role));
    const float tx = r * 2.0f + metrics::px(6);
    plmTextAt(dl, nullptr, ImVec2(pos.x + tx, pos.y), Palette::toU32(palette.text), text,
              maxW - tx);
}

// A column title that sorts: click once to sort by it, again to turn the order round.
void sortHeader(const char* label, int mode) {
    auto& H = g_plmHub;
    ImGui::TableNextColumn();
    const float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton(label, ImVec2(std::max(w, metrics::px(1)), h))) {
        H.filesSortDesc = H.sortMode == mode && !H.filesSortDesc;
        H.sortMode = mode;
    }
    const bool active = H.sortMode == mode;
    const ImU32 ink = Palette::toU32(active || ImGui::IsItemHovered() ? palette.text
                                                                      : palette.textDim);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float arrow = metrics::px(16);
    plmTextAt(dl, nullptr, p, ink, label, w - arrow);
    if (active)
        ui::chevron(dl, ImVec2(p.x + std::min(ImGui::CalcTextSize(label).x, w - arrow) +
                               metrics::px(11), p.y + h * 0.5f),
                    metrics::px(3.5f), H.filesSortDesc ? IM_PI * 1.5f : IM_PI * 0.5f, ink);
}

void drawFilesList(AppState& st, bool wide) {
    auto& H = g_plmHub;
    const int cols = wide ? 4 : 2;
    const float rowH = metrics::px(52), lineH = ImGui::GetTextLineHeight();
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));   // the box is behind it
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(metrics::px(8), metrics::px(4)));
    const bool open = ImGui::BeginTable("##files", cols,
        ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp);
    if (open) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch, 2.6f);
        if (wide) ImGui::TableSetupColumn("type", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthStretch, 1.3f);
        if (wide) ImGui::TableSetupColumn("changes", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableNextRow();
        sortHeader("Name", kSortName);
        if (wide) sortHeader("Type", kSortType);
        sortHeader("Status", kSortStatus);
        if (wide) sortHeader("Changes", kSortChanged);

        showSelected(rowH, 1);
        ImGuiListClipper clip;
        clip.Begin((int)H.filesView.size(), rowH);
        while (clip.Step())
            for (int r = clip.DisplayStart; r < clip.DisplayEnd; ++r) {
                const PlmItemRow& it = H.items[H.filesView[(size_t)r]];
                const bool sel = H.selectedItem == it.itemId;
                ImGui::PushID(it.itemId.c_str());
                ImGui::TableNextRow(0, rowH);
                ImGui::TableNextColumn();
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float nameR = p.x + ImGui::GetContentRegionAvail().x;
                // The row paints its own state below; the Selectable is only its hit area.
                for (ImGuiCol c : {ImGuiCol_Header, ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive})
                    ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
                const float hitH = rowH - metrics::px(8);
                if (ImGui::Selectable("##row", sel, ImGuiSelectableFlags_SpanAllColumns |
                                      ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, hitH))) {
                    H.selectedItem = it.itemId;
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        plmOpenItem(st, it.path, it.kind);
                }
                ImGui::PopStyleColor(3);
                const bool hov = ImGui::IsItemHovered();
                if (sel || hov) {
                    float wash[4];
                    Palette::withAlpha(palette.accent, wash, sel ? 0.16f : 0.06f);
                    ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg1, Palette::toU32(wash));
                }
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float picW = metrics::px(56);
                plmDrawThumb(st, dl, it.path, it.docType, it.kind, p,
                             ImVec2(p.x + picW, p.y + hitH));
                const float tx = p.x + picW + metrics::px(12), top = p.y + (hitH - lineH) * 0.5f;
                const float two = p.y + (hitH - lineH * 2.0f) * 0.5f;
                std::string sub = folderOf(it.path);
                if (!wide) sub = plmKindName(it.docType, it.kind);
                const std::string name = plmItemName(it.path);
                const bool cut = plmTextAt(dl, st.fonts.medium, ImVec2(tx, sub.empty() ? top : two),
                    Palette::toU32(palette.text), name.empty() ? it.itemId : name, nameR - tx);
                if (!sub.empty())
                    plmTextAt(dl, nullptr, ImVec2(tx, two + lineH), Palette::toU32(palette.textDim),
                              sub, nameR - tx);
                if (cut && hov) ImGui::SetTooltip("%s", it.path.c_str());

                if (wide) {
                    ImGui::TableNextColumn();
                    const ImVec2 c = ImGui::GetCursorScreenPos();
                    plmTextAt(dl, nullptr, ImVec2(c.x, top), Palette::toU32(palette.textDim),
                              plmKindName(it.docType, it.kind), ImGui::GetContentRegionAvail().x);
                }
                ImGui::TableNextColumn();
                const ImVec2 s = ImGui::GetCursorScreenPos();
                const float sw = ImGui::GetContentRegionAvail().x;
                const bool both = !wide && changeText(it)[0];
                plmTextAt(dl, nullptr, ImVec2(s.x, both ? two : top),
                          kit::toneU32(plmStatusTone(it)), plmStatusText(it), sw);
                if (both) changeMarker(dl, ImVec2(s.x, two + lineH), it, sw);
                if (wide) {
                    ImGui::TableNextColumn();
                    const ImVec2 m = ImGui::GetCursorScreenPos();
                    changeMarker(dl, ImVec2(m.x, top), it, ImGui::GetContentRegionAvail().x);
                }
                ImGui::PopID();
            }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void drawFilesPictures(AppState& st) {
    auto& H = g_plmHub;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##pictures", ImVec2(0, 0));
    ImGui::PopStyleColor();
    const float gap = metrics::px(12), pad = metrics::px(6);
    const float avail = ImGui::GetContentRegionAvail().x;
    const int cols = std::max(1, (int)((avail + gap) / (metrics::px(164) + gap)));
    const float w = (avail - gap * (float)(cols - 1)) / (float)cols;
    const float lineH = ImGui::GetTextLineHeight(), picH = (w - pad * 2.0f) * 0.72f;
    const float h = pad * 2.0f + picH + metrics::px(6) + lineH * 2.0f;
    const int rows = ((int)H.filesView.size() + cols - 1) / cols;
    showSelected(h + gap, cols);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, gap));
    ImGuiListClipper clip;
    clip.Begin(rows, h + gap);
    while (clip.Step())
        for (int i = clip.DisplayStart * cols;
             i < std::min(clip.DisplayEnd * cols, (int)H.filesView.size()); ++i) {
            const PlmItemRow& it = H.items[H.filesView[(size_t)i]];
            const bool sel = H.selectedItem == it.itemId;
            if (i % cols) ImGui::SameLine();
            ImGui::PushID(it.itemId.c_str());
            const ImVec2 mn = ImGui::GetCursorScreenPos(), mx(mn.x + w, mn.y + h);
            if (ImGui::InvisibleButton("##tile", ImVec2(w, h))) H.selectedItem = it.itemId;
            const bool hov = ImGui::IsItemHovered();
            if (hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                plmOpenItem(st, it.path, it.kind);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (sel || hov) {
                float wash[4];
                Palette::withAlpha(palette.accent, wash, sel ? 0.16f : 0.06f);
                dl->AddRectFilled(mn, mx, Palette::toU32(wash), kit::rowRound());
            }
            const ImVec2 pic(mn.x + pad, mn.y + pad);
            plmDrawThumb(st, dl, it.path, it.docType, it.kind, pic,
                         ImVec2(mx.x - pad, pic.y + picH));
            float y = pic.y + picH + metrics::px(6);
            const float textW = w - pad * 2.0f;
            const bool cut = plmTextAt(dl, st.fonts.medium, ImVec2(pic.x, y),
                                       Palette::toU32(palette.text), plmItemName(it.path), textW);
            y += lineH;
            if (changeText(it)[0]) changeMarker(dl, ImVec2(pic.x, y), it, textW);
            else plmTextAt(dl, nullptr, ImVec2(pic.x, y), Palette::toU32(palette.textDim),
                           plmKindName(it.docType, it.kind), textW);
            if (cut && hov) ImGui::SetTooltip("%s", it.path.c_str());
            ImGui::PopID();
        }
    ImGui::PopStyleVar();
    ImGui::EndChild();
}

// The assemblies, drawings and toolpaths that use the selected file. Clicking one selects it.
void drawUsedIn(AppState& st, const PlmItemRow& it) {
    auto& H = g_plmHub;
    if (H.wuTarget != it.itemId) { H.wuTarget = it.itemId; H.wuErr.clear(); }
    plmEnsureWhereUsed(st);
    ImGui::PushFont(st.fonts.medium);
    ImGui::TextUnformatted("Used in");
    ImGui::PopFont();
    if (H.wuFor != it.itemId || (H.wuLoading && H.wuRows.empty())) {
        kit::spinner("Looking");
        return;
    }
    if (!H.wuErr.empty()) { plmError(H.wuErr); return; }
    if (H.wuRows.empty()) { dimText("Nothing else in this project uses it."); return; }
    std::string pick;
    for (const auto& c : H.wuRows) {
        kit::RowStyle row;
        row.icon = plmKindIcon("", c.kind);
        const std::string name = c.path.empty() ? c.itemId : plmItemName(c.path);
        const std::string times = c.count > 1 ? "x" + std::to_string(c.count) : std::string();
        row.meta = times.c_str();
        ImGui::PushID(c.itemId.c_str());
        if (kit::row("##consumer", name.c_str(), row)) pick = c.itemId;
        ImGui::PopID();
    }
    if (!pick.empty()) { H.selectedItem = pick; s_showSelected = true; }
}

void drawFileDetails(AppState& st, const PlmItemRow& it, bool beside) {
    auto& H = g_plmHub;
    const float avail = ImGui::GetContentRegionAvail().x, gap = metrics::px(12);
    const float picW = beside ? avail : std::min(metrics::px(170), avail * 0.4f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const ImVec2 picEnd(p.x + picW, p.y + picW * (beside ? 0.68f : 0.8f));
    plmDrawThumb(st, ImGui::GetWindowDrawList(), it.path, it.docType, it.kind, p, picEnd);
    ImGui::Dummy(ImVec2(picW, picEnd.y - p.y));
    if (!beside) ImGui::SameLine(0.0f, gap);

    ImGui::BeginGroup();
    const float w = beside ? avail : avail - picW - gap;
    const float close = metrics::px(24);
    const ImVec2 head = ImGui::GetCursorScreenPos();
    ImGui::PushFont(st.fonts.h2);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(
        kit::elide(plmItemName(it.path).c_str(), w - close - metrics::px(4)).c_str());
    ImGui::PopFont();
    kit::itemTooltip(it.path.c_str());
    ImGui::SameLine();
    ImGui::SetCursorScreenPos(ImVec2(head.x + w - close, head.y));
    if (kit::iconButton("close", "cancel_x", "Close details", true, kit::Tone::Neutral, close))
        H.selectedItem.clear();

    const float half = (w - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    const ImVec2 btn(half, 0);
    if (kit::primaryButton("Open", !it.path.empty(), "This entry has no file", btn))
        plmOpenItem(st, it.path, it.kind);
    ImGui::SameLine();
    if (kit::secondaryButton("Show in folder", !it.path.empty(), "This entry has no file", btn))
        ui::revealInFileManager(plmAbsPath(st, it.path));
    if (kit::secondaryButton("History", true, nullptr, btn)) showItemHistory(it.itemId);
    kit::itemTooltip("Every recorded version of this file");
    ImGui::SameLine();
    if (kit::secondaryButton("Release...", true, nullptr, btn)) H.page = PlmPage::Releases;
    kit::itemTooltip("Mark this design as finished on the Releases page");
    ImGui::EndGroup();
    ImGui::Dummy(ImVec2(0, metrics::px(4)));

    kit::keyValueRow("Type", plmKindName(it.docType, it.kind));
    kit::keyValueRow("Status", plmStatusText(it).c_str(), plmStatusTone(it));
    if (changeText(it)[0])
        kit::keyValueRow("Changes", it.change == "D" ? "File is missing from the folder"
                                                     : "Not in a recorded version yet",
                         it.change == "D" ? kit::Tone::Err : kit::Tone::Warn);
    if (!it.partNumber.empty())
        kit::keyValueRow("Part number", it.partNumber.c_str(), kit::Tone::Neutral, true);
    kit::keyValueRow("File", it.path.c_str(), kit::Tone::Neutral, true);
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    drawUsedIn(st, it);
    ImGui::Dummy(ImVec2(0, metrics::px(4)));
    if (plmConfirmAction("untrack", "Stop tracking...",
            "Stop recording changes to this file? The file stays on disk and its earlier "
            "versions stay in History.", "Stop tracking"))
        doUntrack(st, it.itemId);
}

std::string s_selectPath;   // plmSelectItem: applied once the file list has landed

}  // namespace

void plmSelectItem(const char* relPath) { s_selectPath = relPath ? relPath : ""; }

void plmDrawFilesPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureItems(st);
    if (H.itemsProjectDir != st.plmProjectPath()) { plmSpinner("Reading files"); return; }
    if (!H.itemsErr.empty()) { plmError(H.itemsErr); return; }
    if (!s_selectPath.empty()) {
        for (const auto& it : H.items)
            if (it.path == s_selectPath) { H.selectedItem = it.itemId; s_showSelected = true; }
        s_selectPath.clear();
    }

    drawFilesToolbar(st);
    if (H.busy) kit::spinner("Updating");
    drawUntracked(st);
    refreshFilesView();
    ImGui::Dummy(ImVec2(0, metrics::px(2)));

    // A copy: an action inside the panel may clear the selection or replace the rows.
    PlmItemRow picked;
    for (const auto& it : H.items)
        if (it.itemId == H.selectedItem) { picked = it; break; }
    const bool details = !picked.itemId.empty();
    const ImVec2 room = ImGui::GetContentRegionAvail();
    const bool beside = room.x >= metrics::px(720);
    const float gap = metrics::px(12), sideW = metrics::px(304);
    const float belowH = std::max(metrics::px(190), room.y * 0.46f);
    const ImVec2 listSize(details && beside ? room.x - sideW - gap : room.x,
                          details && !beside ? room.y - belowH - gap : room.y);

    ui::pushGlassChildStyle(10.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(metrics::px(8), metrics::px(8)));
    ImGui::BeginChild("##files_box", listSize, ImGuiChildFlags_Borders,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (H.items.empty()) {
        ImGui::Dummy(ImVec2(0, room.y * 0.2f));
        kit::emptyState("body_folder", "No files here yet",
                        "Save a design in this project, or use Add files to bring in what you have.");
    } else if (H.filesView.empty()) {
        ImGui::Dummy(ImVec2(0, room.y * 0.2f));
        const bool searching = H.filesQuery[0] != '\0';
        if (kit::emptyState("body_folder", searching ? "No file matches your search"
                                                     : "No files of this type",
                            searching ? "Try part of the name, a type such as assembly, or a "
                                        "part number."
                                      : "This project has other files.", "Show all files")) {
            H.filesQuery[0] = '\0';
            H.kindFilter = kFilesAll;
        }
    } else if (H.filesPictures) {
        drawFilesPictures(st);
    } else {
        drawFilesList(st, listSize.x >= metrics::px(600));
    }
    ImGui::EndChild();
    if (details) {
        if (beside) ImGui::SameLine(0.0f, gap);
        else ImGui::SetCursorPosY(ImGui::GetCursorPosY() + gap - ImGui::GetStyle().ItemSpacing.y);
        ImGui::BeginChild("##file_details", ImVec2(0, 0), ImGuiChildFlags_Borders);
        drawFileDetails(st, picked, beside);
        ImGui::EndChild();
    }
    ImGui::PopStyleVar();
    ui::popGlassChildStyle();
}

// ---- History ------------------------------------------------------------------

std::string plmEntryHeadline(const PlmEntryRow& e) {
    if (!e.releaseRev.empty())
        return "Released " + plmItemName(e.releasePath) + ", rev " + e.releaseRev;
    if (!e.message.empty()) return e.message;
    const bool unchanged = e.summary.empty() || e.summary == "No changes." ||
                           e.summary == "No design changes.";
    if (unchanged) return "Saved";
    return e.summary.back() == '.' ? e.summary.substr(0, e.summary.size() - 1) : e.summary;
}

namespace {

// One item an entry changed (plm_history {commit}).
struct ChangeRow {
    std::string itemId, path, kind, docType, summary;
    std::string since;            // answer to "Compare with now" ("" = not asked)
    bool        sincePending = false;
};

// The selected entry's own details, fetched when it is selected.
struct EntryDetail {
    std::string commit, head, err;
    int         gen = -1;
    bool        loading = false;
    std::vector<ChangeRow> changes;
};
EntryDetail s_detail;

void ensureEntryDetail(AppState& st, const std::string& commit) {
    auto& D = s_detail;
    const int gen = g_plmHub.generation;
    if (D.commit == commit && D.gen == gen) return;
    D = EntryDetail{};
    D.commit = commit;
    D.gen = gen;
    D.loading = true;
    nlohmann::json p = pathParam(st);
    p["commit"] = commit;
    st.rpc.call("plm_history", p, [commit, gen](const core::RpcResult& r) {
        auto& D = s_detail;
        if (D.commit != commit || D.gen != gen) return;
        D.loading = false;
        if (!plmOk(r, D.err)) return;
        D.head = r.result.value("head", "");
        const auto entries = r.result.find("entries");
        if (entries == r.result.end() || !entries->is_array() || entries->empty()) return;
        const auto changes = entries->front().find("changes");
        if (changes == entries->front().end() || !changes->is_array()) return;
        for (const auto& c : *changes)
            D.changes.push_back({c.value("item_id", ""), c.value("path", ""), c.value("kind", ""),
                                 c.value("doc_type", ""), c.value("summary", "")});
    });
}

// How one item at the selected entry differs from the same item today, in words.
void compareWithNow(AppState& st, ChangeRow& row) {
    auto& D = s_detail;
    row.sincePending = true;
    nlohmann::json p = pathParam(st);
    p["item_id"] = row.itemId;
    p["commit_a"] = D.commit;
    p["commit_b"] = D.head;
    const std::string commit = D.commit, item = row.itemId;
    st.rpc.call("plm_compare", p, [commit, item](const core::RpcResult& r) {
        if (s_detail.commit != commit) return;
        for (auto& c : s_detail.changes) {
            if (c.itemId != item) continue;
            c.sincePending = false;
            std::string err;
            if (!plmOk(r, err)) { c.since = err; return; }
            const std::string sum = r.result.value("summary", "");
            c.since = sum.empty() || sum == "No changes." || sum == "No design changes."
                ? "Nothing has changed in it since." : "Since then: " + sum;
        }
    });
}

void restoreProject(AppState& st, const std::string& commit) {
    g_plmHub.busy = true;
    nlohmann::json p = pathParam(st);
    p["commit"] = commit;
    st.rpc.call("plm_restore", p, [&st](const core::RpcResult& r) {
        g_plmHub.busy = false;
        std::string h;
        if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
        g_plmHub.selectedEntry.clear();
        st.toast(ui::ToastLevel::Success, "Restored and saved as the latest version");
        plmInvalidate();
    });
}

std::tm localDay(const std::string& iso) {
    const std::time_t t = (std::time_t)plmIsoToUnix(iso);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return tm;
}

// "Today", "Yesterday", "December 27", "December 27, 2025".
std::string dayHeading(const std::tm& day) {
    std::tm now{};
    const std::time_t t = std::time(nullptr);
#ifdef _WIN32
    localtime_s(&now, &t);
#else
    localtime_r(&t, &now);
#endif
    if (day.tm_year == now.tm_year && day.tm_yday == now.tm_yday) return "Today";
    std::tm y = now;
    y.tm_mday -= 1;
    y.tm_isdst = -1;
    std::mktime(&y);
    if (day.tm_year == y.tm_year && day.tm_yday == y.tm_yday) return "Yesterday";
    char buf[48];
    std::strftime(buf, sizeof(buf), day.tm_year == now.tm_year ? "%B %d" : "%B %d, %Y", &day);
    std::string out = buf;
    if (const size_t z = out.find(" 0"); z != std::string::npos) out.erase(z + 1, 1);
    return out;
}

std::string clockTime(const std::string& iso) {
    const std::tm tm = localDay(iso);
    char buf[16];
    std::strftime(buf, sizeof(buf), "%H:%M", &tm);
    return buf;
}

bool containsNoCase(const std::string& hay, const char* needle) {
    const std::string n = needle;
    return std::search(hay.begin(), hay.end(), n.begin(), n.end(), [](char a, char b) {
        return std::tolower((unsigned char)a) == std::tolower((unsigned char)b);
    }) != hay.end();
}

bool entryPasses(const PlmEntryRow& e) {
    const auto& H = g_plmHub;
    if (H.histKind == 1 && e.kind != "checkpoint") return false;
    if (H.histKind == 2 && e.kind != "release") return false;
    if (!H.histAuthorFilter.empty() && e.author != H.histAuthorFilter) return false;
    if (H.histActor == 1 && e.authorKind == "ai") return false;
    if (H.histActor == 2 && e.authorKind != "ai") return false;
    return !H.histSearch[0] || containsNoCase(plmEntryHeadline(e), H.histSearch) ||
           containsNoCase(e.message, H.histSearch) || containsNoCase(e.summary, H.histSearch) ||
           containsNoCase(e.author, H.histSearch);
}

// Entries nobody named: automatic saves and checkpoints that changed no design.
bool entryIsQuiet(const PlmEntryRow& e) {
    if (e.scope == "planning" || e.kind == "release") return false;
    return e.message.empty() || e.message == "No design changes.";
}

void clearHistoryFilters() {
    auto& H = g_plmHub;
    H.histItemFilter.clear();
    H.histAuthorFilter.clear();
    H.histActor = H.histKind = H.histScope = 0;
    H.histSearch[0] = '\0';
    H.histGen = -1;
}

void drawHistoryFilters() {
    auto& H = g_plmHub;
    static const char* kKinds[] = {"Everything", "Checkpoints", "Releases"};
    const float avail = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    float kindsW = 0.0f;
    for (const char* k : kKinds) kindsW = std::max(kindsW, ImGui::CalcTextSize(k).x);
    kindsW = 3.0f * (kindsW + 2.0f * kit::padX());
    const float filterW = metrics::px(110);
    const bool oneRow = avail >= kindsW + filterW + metrics::px(200) + gap * 2.0f;
    ImGui::SetNextItemWidth(oneRow ? avail - kindsW - filterW - gap * 2.0f
                                   : avail - filterW - gap);
    ImGui::InputTextWithHint("##hist_search", "Search history", H.histSearch,
                             sizeof(H.histSearch));
    if (oneRow) {
        ImGui::SameLine();
        (void)kit::segmented("##hist_kind", kKinds, 3, &H.histKind, kindsW);
    }
    ImGui::SameLine();
    const int active = (H.histScope != 0) + (H.histActor != 0) + !H.histAuthorFilter.empty() +
                       !H.histItemFilter.empty();
    if (kit::popoverBegin("##hist_filters", "Filters", "filter_funnel", active)) {
        ImGui::Dummy(ImVec2(metrics::px(300), 0));
        static unsigned long long itemRevision = ~0ULL, authorRevision = ~0ULL;
        static std::vector<std::string> itemNames, authorNames;
        if (itemRevision != H.itemsRevision) {
            itemRevision = H.itemsRevision;
            itemNames.assign(1, "All files");
            for (const auto& item : H.items) itemNames.push_back(item.path);
        }
        int item = 0;
        for (size_t i = 0; i < H.items.size(); ++i)
            if (H.items[i].itemId == H.histItemFilter) { item = (int)i + 1; break; }
        if (kit::fieldCombo("##hist_item", "File", &item, itemNames)) {
            H.histItemFilter = item > 0 ? H.items[(size_t)item - 1].itemId : "";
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
        const auto author = std::find(authorNames.begin(), authorNames.end(), H.histAuthorFilter);
        int who = author == authorNames.end() ? 0 : (int)(author - authorNames.begin());
        if (kit::fieldCombo("##hist_author", "Person", &who, authorNames))
            H.histAuthorFilter = who > 0 ? authorNames[(size_t)who] : "";
        static const char* kActor[] = {"All", "People", "AI"};
        (void)kit::fieldEnum("##hist_actor", "Made by", &H.histActor, kActor, 3);
        static const char* kScope[] = {"Designs", "Planning", "Both"};
        if (kit::fieldEnum("##hist_scope", "Changes to", &H.histScope, kScope, 3)) H.histGen = -1;
        if (active && kit::secondaryButton("Clear filters")) clearHistoryFilters();
        kit::popoverEnd();
    }
    if (!oneRow) (void)kit::segmented("##hist_kind", kKinds, 3, &H.histKind);
    // A file filter often arrives from another page, so it stays in plain sight.
    if (!H.histItemFilter.empty()) {
        std::string name = "one file";
        for (const auto& it : H.items)
            if (it.itemId == H.histItemFilter) { name = plmItemName(it.path); break; }
        kit::chip(("Only " + name).c_str(), kit::Tone::Accent);
        ImGui::SameLine();
        if (kit::iconButton("##clear_item", "cancel_x", "Show every file again", true,
                            kit::Tone::Neutral, metrics::px(22))) {
            H.histItemFilter.clear();
            H.histGen = -1;
        }
    }
}

struct TimelineRow { std::string title, sub, chip; kit::Tone tone; std::string author; bool selected; };

// One line of the timeline; returns true when clicked. An empty author draws a folded group.
bool timelineRow(AppState& st, const char* id, const TimelineRow& r) {
    const float lineH = ImGui::GetTextLineHeight();
    const float h = lineH * 2.0f + metrics::px(16), rad = metrics::px(15);
    const bool clicked = kit::rowBegin(id, h, r.selected);
    const ImVec2 mn = ImGui::GetItemRectMin(), mx = ImGui::GetItemRectMax();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(mn.x + metrics::px(10) + rad, (mn.y + mx.y) * 0.5f);
    if (r.author.empty())
        plmDrawIcon(dl, "save", c, metrics::px(18), Palette::toU32(palette.textDim));
    else
        plmDrawAvatar(dl, r.author, c, rad);
    float right = mx.x - metrics::px(12);
    if (!r.chip.empty()) {
        const float w = ImGui::CalcTextSize(r.chip.c_str()).x + metrics::U(3.0f);
        ImGui::SetCursorScreenPos(ImVec2(right - w, c.y - (lineH + metrics::U(1.0f)) * 0.5f));
        kit::chip(r.chip.c_str(), r.tone);
        right -= w + metrics::px(10);
    }
    const float x = c.x + rad + metrics::px(12);
    plmTextAt(dl, st.fonts.medium, ImVec2(x, mn.y + metrics::px(7)),
              Palette::toU32(palette.text), r.title, right - x);
    plmTextAt(dl, nullptr, ImVec2(x, mn.y + metrics::px(9) + lineH),
              Palette::toU32(palette.textDim), r.sub, right - x);
    kit::rowEnd();
    return clicked;
}

void drawTimeline(AppState& st) {
    auto& H = g_plmHub;
    static std::set<std::string> opened;   // folded runs the user expanded, by first entry
    std::vector<const PlmEntryRow*> rows;
    for (const auto& e : H.history) if (entryPasses(e)) rows.push_back(&e);
    if (rows.empty()) {
        if (kit::emptyState("history", "Nothing matches", "No version fits these filters.",
                            "Clear filters"))
            clearHistoryFilters();
        return;
    }
    if (std::none_of(rows.begin(), rows.end(),
                     [&](const PlmEntryRow* e) { return e->commit == H.selectedEntry; }))
        H.selectedEntry = rows.front()->commit;

    const auto drawEntry = [&](const PlmEntryRow& e) {
        TimelineRow r{plmEntryHeadline(e), e.author + ", " + clockTime(e.authoredAt), "",
                      kit::Tone::Neutral, e.author.empty() ? "?" : e.author,
                      H.selectedEntry == e.commit};
        if (e.kind == "release")         { r.chip = "Release";    r.tone = kit::Tone::Ok; }
        else if (e.kind == "restore")    { r.chip = "Restore";    r.tone = kit::Tone::Info; }
        else if (e.kind == "checkpoint") { r.chip = "Checkpoint"; r.tone = kit::Tone::Accent; }
        if (timelineRow(st, e.commit.c_str(), r)) H.selectedEntry = e.commit;
    };
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                        ImVec2(ImGui::GetStyle().ItemSpacing.x, metrics::px(2)));
    int year = -1, yday = -1;
    for (size_t i = 0; i < rows.size();) {
        const std::tm day = localDay(rows[i]->authoredAt);
        if (day.tm_year != year || day.tm_yday != yday) {
            if (year >= 0) ImGui::Dummy(ImVec2(0, metrics::px(10)));
            year = day.tm_year; yday = day.tm_yday;
            ImGui::PushFont(st.fonts.medium);
            ImGui::PushStyleColor(ImGuiCol_Text, kit::toneVec(kit::Tone::Neutral));
            ImGui::TextUnformatted(dayHeading(day).c_str());
            ImGui::PopStyleColor();
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, metrics::px(2)));
        }
        // A run of unnamed saves within the day folds into one line.
        size_t end = i;
        while (end < rows.size() && entryIsQuiet(*rows[end])) {
            const std::tm d = localDay(rows[end]->authoredAt);
            if (d.tm_year != year || d.tm_yday != yday) break;
            ++end;
        }
        if (end - i < 2) { drawEntry(*rows[i]); ++i; continue; }
        const std::string key = rows[i]->commit;
        const bool open = opened.count(key) != 0;
        const std::string from = clockTime(rows[end - 1]->authoredAt);
        const std::string to = clockTime(rows[i]->authoredAt);
        TimelineRow fold{plmCount((int)(end - i), "automatic save", "automatic saves"),
                         (from == to ? from : from + " to " + to) +
                             (open ? ", click to fold" : ", click to show"),
                         "", kit::Tone::Neutral, "", false};
        if (timelineRow(st, ("fold" + key).c_str(), fold)) {
            if (open) opened.erase(key); else opened.insert(key);
        }
        if (open) {
            ImGui::Indent(metrics::px(18));
            for (size_t k = i; k < end; ++k) drawEntry(*rows[k]);
            ImGui::Unindent(metrics::px(18));
        }
        i = end;
    }
    ImGui::PopStyleVar();
}

void drawChangeRow(AppState& st, ChangeRow& c) {
    ImGui::PushID(c.itemId.c_str());
    const float pic = metrics::px(56);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    plmDrawThumb(st, ImGui::GetWindowDrawList(), c.path, c.docType, c.kind, p,
                 ImVec2(p.x + pic * 1.25f, p.y + pic));
    ImGui::Dummy(ImVec2(pic * 1.25f, pic));
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s as it looks today", plmItemName(c.path).c_str());
    ImGui::SameLine(0.0f, metrics::px(12));
    ImGui::BeginGroup();
    ImGui::PushFont(st.fonts.medium);
    ImGui::TextUnformatted(plmItemName(c.path).c_str());
    ImGui::PopFont();
    kit::itemTooltip(c.path.c_str());
    kit::dimText(c.summary.c_str());
    if (c.sincePending) {
        kit::spinner("Comparing");
    } else if (!c.since.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(c.since.c_str());
        ImGui::PopTextWrapPos();
    } else if (s_detail.head != s_detail.commit && kit::secondaryButton("Compare with now")) {
        compareWithNow(st, c);
    }
    ImGui::EndGroup();
    kit::gapRow();
    ImGui::PopID();
}

void drawEntryDetail(AppState& st) {
    auto& H = g_plmHub;
    const auto it = std::find_if(H.history.begin(), H.history.end(), [&](const PlmEntryRow& e) {
        return e.commit == H.selectedEntry;
    });
    if (it == H.history.end()) return;
    const PlmEntryRow& e = *it;
    ensureEntryDetail(st, e.commit);
    plmBoxBegin("##entry", nullptr);
    ImGui::PushFont(st.fonts.h2);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(plmEntryHeadline(e).c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    kit::dimText((e.author + ". " + dayHeading(localDay(e.authoredAt)) + " at " + clockTime(e.authoredAt)).c_str());
    if (!e.releaseRev.empty() && !e.message.empty()) {
        kit::gapRow();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(e.message.c_str());
        ImGui::PopTextWrapPos();
    }
    kit::gapRow();
    if (plmConfirmAction("restore", "Restore this version...",
            "Put every file in the project back to how it was at this point? Save a checkpoint "
            "first to keep your current changes. Nothing is lost: the versions in between stay "
            "in History.", "Restore project"))
        restoreProject(st, e.commit);
    kit::gapSection();
    ImGui::PushFont(st.fonts.medium);
    ImGui::TextUnformatted("What changed");
    ImGui::PopFont();
    kit::gapRow();
    auto& D = s_detail;
    if (!D.loading && D.err.empty() && D.changes.empty() && !e.releaseItem.empty()) {
        // A release usually changes nothing in the design; show what was frozen anyway.
        ChangeRow frozen{e.releaseItem, e.releasePath, "", "",
                         "The design itself did not change. Releasing froze it as it was."};
        for (const auto& item : H.items)
            if (item.itemId == e.releaseItem) { frozen.kind = item.kind; frozen.docType = item.docType; }
        D.changes.push_back(std::move(frozen));
    }
    if (D.loading) kit::spinner("Reading this version");
    else if (!D.err.empty()) plmError(D.err);
    else if (D.changes.empty())
        kit::dimText(e.scope == "planning" ? "Only planning changed: tasks, issues or milestones."
                                          : "No design was different from the version before.");
    else for (auto& c : D.changes) drawChangeRow(st, c);
    plmBoxEnd();
}

}  // namespace

void plmDrawHistoryPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureHistory(st);
    plmEnsureItems(st);   // names for the file filter

    drawHistoryFilters();
    ImGui::Dummy(ImVec2(0, metrics::px(6)));
    if (!H.histErr.empty()) { plmError(H.histErr); return; }
    if (H.history.empty() && (H.histLoading || H.histGen == -1)) {
        plmSpinner("Reading history");
        return;
    }
    if (H.history.empty()) {
        plmEmptyState("history", "No history yet",
                      "Save a design or a checkpoint and it appears here.");
        return;
    }
    // Side by side when there is room; otherwise the details follow the timeline.
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const bool wide = avail.x >= metrics::px(760);
    const float gap = metrics::px(16);
    const float listW = wide ? (avail.x - gap) * 0.54f : avail.x;
    const float listH = wide ? avail.y : avail.y * 0.55f;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("##hist_list", ImVec2(listW, listH));
    drawTimeline(st);
    ImGui::EndChild();
    if (wide) ImGui::SameLine(0.0f, gap);
    else ImGui::Dummy(ImVec2(0, metrics::px(6)));
    ImGui::BeginChild("##hist_detail", ImVec2(0, 0));
    drawEntryDetail(st);
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

// ---- Releases -----------------------------------------------------------------

namespace {
std::string s_releaseItem;   // item whose release popup is open
char        s_releaseNote[256] = {};
char        s_releaseSearch[96] = {};

void doRelease(AppState& st, const std::string& itemId, bool confirm) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true; H.actionErr.clear();
    nlohmann::json p = pathParam(st);
    p["item_id"] = itemId;
    // Left empty, the note is drafted from what changed, unless this project drafts nothing.
    p["message"] = !s_releaseNote[0] && H.overview.aiMode == "manual" ? "Released" : s_releaseNote;
    p["confirm"] = confirm;
    st.rpc.call("plm_release", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        if (!plmOk(r, H.actionErr)) return;
        st.toast(ui::ToastLevel::Success, "Released revision " + r.result.value("rev", ""));
        s_releaseItem.clear(); s_releaseNote[0] = '\0';
        plmInvalidate();
    });
}

void startNextRevision(AppState& st, const std::string& itemId) {
    auto& H = g_plmHub;
    if (H.busy) return;
    H.busy = true; H.actionErr.clear();
    nlohmann::json p = pathParam(st);
    p["item_id"] = itemId;
    p["start_new_rev"] = true;
    st.rpc.call("plm_item_set", p, [&st](const core::RpcResult& r) {
        auto& H = g_plmHub;
        H.busy = false;
        std::string err;
        if (!plmOk(r, err)) { st.toast(ui::ToastLevel::Error, err); return; }
        st.toast(ui::ToastLevel::Success,
                 "Revision " + r.result.value("working_rev", "") + " started. You can edit again.");
        plmInvalidate();
    });
}

const PlmReleaseRow* currentRelease(const PlmItemRow& it) {
    for (auto r = it.releases.rbegin(); r != it.releases.rend(); ++r)
        if (r->lifecycle == "Released") return &*r;
    return nullptr;
}

void openEntry(const std::string& commit) {
    clearHistoryFilters();
    g_plmHub.selectedEntry = commit;
    g_plmHub.page = PlmPage::History;
}

void releasePopup(AppState& st, const PlmItemRow& it) {
    auto& H = g_plmHub;
    // Hangs from the button that opened it, right edges aligned.
    const ImVec2 below(ImGui::GetItemRectMax().x, ImGui::GetItemRectMax().y + metrics::px(4));
    ImGui::SetNextWindowPos(below, ImGuiCond_Appearing, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(metrics::px(400), 0));
    if (!ImGui::BeginPopup("##release")) return;
    if (s_releaseItem != it.itemId) ImGui::CloseCurrentPopup();   // it went through
    ImGui::PushFont(st.fonts.h2);
    ImGui::TextUnformatted(("Release " + plmItemName(it.path) + ", rev " + it.workingRev).c_str());
    ImGui::PopFont();
    kit::dimText("Releasing locks this revision so everyone builds the same thing. To change it "
                 "later, start the next revision.");
    kit::gapRow();
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##note", "Note, such as \"Ready to machine\" (optional)",
                             s_releaseNote, sizeof(s_releaseNote));
    if (!H.actionErr.empty()) {
        kit::gapRow();
        kit::inlineStatus(H.actionErr.c_str(), kit::Tone::Warn);
        kit::dimText("You can fix this first, or release it as it is.");
    }
    kit::gapSection();
    if (H.actionErr.empty()) {
        if (kit::primaryButton(("Release rev " + it.workingRev).c_str(), !H.busy, "Releasing"))
            doRelease(st, it.itemId, false);
    } else if (kit::primaryButton("Release anyway", !H.busy, "Releasing")) {
        doRelease(st, it.itemId, true);
    }
    ImGui::SameLine();
    if (kit::secondaryButton("Cancel")) ImGui::CloseCurrentPopup();
    if (H.busy) { ImGui::SameLine(); kit::spinner("Releasing"); }
    ImGui::EndPopup();
}

// Picture, name, where it stands, and the one thing to do next.
void releaseRow(AppState& st, const PlmItemRow& it) {
    auto& H = g_plmHub;
    ImGui::PushID(it.itemId.c_str());
    const float lineH = ImGui::GetTextLineHeight(), pic = metrics::px(48);
    const float h = pic + metrics::px(14), w = ImGui::GetContentRegionAvail().x;
    const ImVec2 mn = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float cy = mn.y + h * 0.5f;
    const bool released = it.lifecycle == "Released";

    const ImVec2 picMn(mn.x, cy - pic * 0.5f), picMx(mn.x + pic * 1.25f, cy + pic * 0.5f);
    plmDrawThumb(st, dl, it.path, it.docType, it.kind, picMn, picMx);
    ImGui::SetCursorScreenPos(picMn);
    if (ImGui::InvisibleButton("##open", ImVec2(picMx.x - picMn.x, pic)))
        plmOpenItem(st, it.path, it.kind);
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Open %s", it.path.c_str());

    const std::string action = released ? std::string("Start next revision")
                                        : "Release rev " + it.workingRev + "...";
    const float btnW = metrics::px(158);
    const float btnX = mn.x + w - btnW;
    ImGui::SetCursorScreenPos(ImVec2(btnX, cy - ImGui::GetFrameHeight() * 0.5f));
    if (released) {
        if (kit::secondaryButton(action.c_str(), !H.busy, "Working", ImVec2(btnW, 0)))
            startNextRevision(st, it.itemId);
        kit::itemTooltip("Unlocks the design for changes. The released revision is kept.");
    } else {
        if (kit::secondaryButton(action.c_str(), !H.busy, "Working", ImVec2(btnW, 0))) {
            s_releaseItem = it.itemId;
            s_releaseNote[0] = '\0';
            H.actionErr.clear();
            ImGui::OpenPopup("##release");
        }
        releasePopup(st, it);
    }

    // Name on the left, status in a column of its own when the row is wide enough.
    const float x = picMx.x + metrics::px(14);
    const float right = btnX - metrics::px(16);
    std::string status = plmStatusText(it), detail = plmKindName(it.docType, it.kind);
    if (!it.partNumber.empty()) detail += ", " + it.partNumber;
    std::string since;
    if (const PlmReleaseRow* rel = currentRelease(it))
        since = released ? plmWhen(rel->releasedAt) : "Rev " + rel->rev + " is the released one";
    const ImU32 ink = Palette::toU32(palette.text), dim = Palette::toU32(palette.textDim);
    const ImU32 tone = kit::toneU32(plmStatusTone(it));
    const float top = cy - lineH - metrics::px(1), bottom = cy + metrics::px(1);
    const bool columns = right - x > metrics::px(420);
    const float nameR = columns ? x + (right - x) * 0.52f : right;
    plmTextAt(dl, st.fonts.medium, ImVec2(x, top), ink, plmItemName(it.path), nameR - x);
    if (columns) {
        plmTextAt(dl, nullptr, ImVec2(x, bottom), dim, detail, nameR - x);
        const float sx = nameR + metrics::px(12), dot = metrics::px(4);
        const float sy = since.empty() ? cy - lineH * 0.5f : top;
        dl->AddCircleFilled(ImVec2(sx + dot, sy + lineH * 0.5f), dot, tone);
        const float tx = sx + dot * 2.0f + metrics::px(8);
        plmTextAt(dl, nullptr, ImVec2(tx, sy), ink, status, right - tx);
        if (!since.empty()) plmTextAt(dl, nullptr, ImVec2(tx, bottom), dim, since, right - tx);
    } else {
        plmTextAt(dl, nullptr, ImVec2(x, bottom), released ? tone : dim, status, nameR - x);
    }
    ImGui::SetCursorScreenPos(mn);
    ImGui::Dummy(ImVec2(w, h));
    dl->AddLine(ImVec2(mn.x, mn.y + h), ImVec2(mn.x + w, mn.y + h), controlBorderU32(0.35f),
                metrics::stroke(1.0f));
    ImGui::PopID();
}

void drawReplacedRevisions() {
    int count = 0;
    for (const auto& it : g_plmHub.items)
        for (const auto& r : it.releases) count += r.lifecycle == "Superseded";
    if (count == 0) return;
    kit::gapRow();
    if (!kit::disclosure(("Replaced revisions (" + std::to_string(count) + ")").c_str())) return;
    kit::dimText("Older revisions that a newer one took over from. They stay in History.");
    for (const auto& it : g_plmHub.items)
        for (const auto& r : it.releases) {
            if (r.lifecycle != "Superseded") continue;
            const std::string title = plmItemName(it.path) + ", rev " + r.rev;
            const std::string when = plmWhen(r.releasedAt);
            kit::RowStyle row;
            row.icon = plmKindIcon(it.docType, it.kind);
            row.meta = when.c_str();
            ImGui::PushID(it.itemId.c_str());
            if (kit::row(r.rev.c_str(), title.c_str(), row) && !r.commit.empty())
                openEntry(r.commit);
            ImGui::PopID();
        }
}
}  // namespace

void plmDrawReleasesPage(AppState& st) {
    auto& H = g_plmHub;
    plmEnsureItems(st);
    if (!H.itemsErr.empty()) { plmError(H.itemsErr); return; }
    if (H.itemsLoading && H.items.empty()) { plmSpinner("Reading designs"); return; }
    if (H.items.empty()) {
        plmEmptyState("spec_check", "Nothing to release yet",
                      "Save a design in this project, then release it here when it is finished.");
        return;
    }
    if (H.items.size() > 10) {
        ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x, metrics::px(320)));
        ImGui::InputTextWithHint("##rel_search", "Search designs", s_releaseSearch,
                                 sizeof(s_releaseSearch));
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
    } else {
        s_releaseSearch[0] = '\0';
    }
    // Designs before documents, by name.
    std::vector<const PlmItemRow*> work, done;
    for (const auto& it : H.items)
        if (!s_releaseSearch[0] || containsNoCase(it.path, s_releaseSearch) ||
            containsNoCase(it.partNumber, s_releaseSearch))
            (it.lifecycle == "Released" ? done : work).push_back(&it);
    for (auto* group : {&work, &done})
        std::stable_sort(group->begin(), group->end(), [](const PlmItemRow* a, const PlmItemRow* b) {
            const bool da = plmKindHasPicture(a->kind), db = plmKindHasPicture(b->kind);
            return da != db ? da : plmItemName(a->path) < plmItemName(b->path);
        });

    const auto section = [&](const char* id, const std::string& title, const char* empty,
                             const std::vector<const PlmItemRow*>& rows) {
        plmBoxBegin(id, title.c_str());
        if (rows.empty()) kit::dimText(empty);
        for (const PlmItemRow* it : rows) releaseRow(st, *it);
        plmBoxEnd();
        ImGui::Dummy(ImVec2(0, metrics::px(4)));
    };
    if (work.empty() && done.empty()) {
        kit::dimText("No design has that name.");
    } else {
        section("##work", "Being worked on (" + std::to_string(work.size()) + ")",
                "Everything here is released.", work);
        section("##done", "Released (" + std::to_string(done.size()) + ")",
                "Release a design when it is finished and it moves here.", done);
    }
    drawReplacedRevisions();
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

void doAddRemote(AppState& st) {
    auto& H = g_plmHub;
    if (H.busy || !H.shareLocation[0]) return;
    H.busy = true; H.actionErr.clear();
    static const char* kKinds[] = {"folder", "ssh", "https"};
    const int k = std::clamp(H.shareKind, 0, 2);
    nlohmann::json p = pathParam(st);
    p["kind"] = kKinds[k];
    p["url"]  = H.shareLocation;
    p["name"] = H.shareName[0] ? H.shareName
                               : (k == 0 ? "Team folder" : "Team server");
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

void drawShareProjectDialog(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    if (s_shareOpen) {
        ImGui::OpenPopup("Share this project##plm_share");
        s_shareOpen = false;   // consume: the popup now owns its lifetime
    }
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(),
                            ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Share this project##plm_share", nullptr,
                                ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 420 * S);
    dimText("Pick where the team meets: a folder everyone can reach, or a server "
            "you control. Everyone keeps a full private copy of the project and "
            "Sync brings changes together.");
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 4 * S));

    struct KindOpt { const char* label; const char* hint; };
    static const KindOpt kOpts[] = {
        {"Shared folder",  "A folder everyone can reach — a network drive or shared disk."},
        {"Server (SSH)",   "Your own server, reached over SSH."},
        {"Server (HTTPS)", "A server you control, reached over HTTPS."},
    };
    for (int i = 0; i < 3; ++i) {
        if (i) ImGui::SameLine();
        const bool sel = (H.shareKind == i);
        ImGui::PushStyleColor(ImGuiCol_Button, sel
            ? ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.30f)
            : ImVec4(palette.button[0], palette.button[1], palette.button[2], 0.5f));
        if (ImGui::Button(kOpts[i].label)) H.shareKind = i;
        ImGui::PopStyleColor();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", kOpts[i].hint);
    }

    ImGui::Dummy(ImVec2(0, 4 * S));
    if (H.shareKind == 0) {
        dimText("The folder everyone can reach:");
        ImGui::SetNextItemWidth(-(84 * S));
        ImGui::InputTextWithHint("##share_loc", "e.g. a network drive or shared disk",
                                 H.shareLocation, sizeof(H.shareLocation));
        ImGui::SameLine();
        if (ImGui::Button("Browse\xe2\x80\xa6", ImVec2(76 * S, 0))) {
            std::string abs = ui::openFolderDialog();
            if (!abs.empty())
                std::snprintf(H.shareLocation, sizeof(H.shareLocation), "%s",
                              abs.c_str());
        }
    } else {
        dimText("The server address for this project:");
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##share_loc",
            H.shareKind == 1 ? "e.g. user@host:projects/gearbox"
                             : "e.g. https://host/projects/gearbox",
            H.shareLocation, sizeof(H.shareLocation));
    }

    ImGui::Dummy(ImVec2(0, 4 * S));
    dimText("You'll appear to the team as:");
    ImGui::SetNextItemWidth(240 * S);
    ImGui::InputTextWithHint("##share_disp", "your name",
                             H.shareDisplay, sizeof(H.shareDisplay));
    dimText("Name this location (optional):");
    ImGui::SetNextItemWidth(240 * S);
    ImGui::InputTextWithHint("##share_name",
                             H.shareKind == 0 ? "Team folder" : "Team server",
                             H.shareName, sizeof(H.shareName));

    ui::kit::inlineStatus(H.actionErr.c_str(), ui::kit::Tone::Err);
    ImGui::Dummy(ImVec2(0, 6 * S));
    if (H.busy) {
        plmSpinner("Connecting");
    } else {
        if (ui::kit::primaryButton("Connect", H.shareLocation[0] != '\0',
                                   "Pick a folder or enter an address first"))
            doAddRemote(st);
        ImGui::SameLine();
        if (ui::kit::secondaryButton("Cancel")) {
            H.actionErr.clear();
            ImGui::CloseCurrentPopup();
        }
    }
    if (s_shareClose) { s_shareClose = false; ImGui::CloseCurrentPopup(); }
    ImGui::EndPopup();
}

// One shared-location card: kind + capabilities, where it lives, how you appear
// to the team there, the Sync button and the last sync's plain-language result.
void drawRemoteCard(AppState& st, const PlmRemoteRow& rm) {
    auto& H = g_plmHub;
    ImGui::PushID(rm.id.c_str());
    (void)ui::kit::cardBegin("##remote", rm.name.c_str(), teamKindIcon(rm.kind));
    ui::kit::chip(teamKindLabel(rm.kind), ui::kit::Tone::Accent);
    if (rm.canLive) {
        ImGui::SameLine();
        ui::kit::chip("Live editing", ui::kit::Tone::Ok, /*dot=*/true,
                      "Everyone edits one design together \xe2\x80\x94 the server "
                      "keeps a single ordered history. No Sync, no locks.");
    }
    if (rm.canLock) {
        ImGui::SameLine();
        ui::kit::chip("Editing locks", ui::kit::Tone::Ok, /*dot=*/true,
                      "This location shares who is editing what.");
    }
    if (!rm.url.empty())
        ui::kit::keyValueRow("Location", rm.url.c_str(), ui::kit::Tone::Neutral,
                             /*copyable=*/true);
    if (!rm.identityDisplay.empty())
        ui::kit::keyValueRow("You appear as", rm.identityDisplay.c_str());

    const bool syncing = (H.syncingRemote == rm.id);
    if (rm.canLive) {
        // A live server orders every edit itself — there is nothing to Sync and
        // no advisory lock to take. The card shows the session instead.
        auto& L = H.live;
        const bool here = L.joined && L.remoteId == rm.id;
        if (here) {
            ui::kit::chip(L.connected ? "LIVE" : "LIVE \xc2\xb7 reconnecting",
                          L.connected ? ui::kit::Tone::Ok : ui::kit::Tone::Warn,
                          /*dot=*/true,
                          L.connected
                              ? "This machine is in a live editing session."
                              : "The connection dropped \xe2\x80\x94 reconnecting; "
                                "edits resume once it is back.");
            std::string itemName = L.itemId;
            for (const auto& it : H.items)
                if (it.itemId == L.itemId) {
                    if (!it.path.empty()) itemName = it.path;
                    break;
                }
            ui::kit::keyValueRow("Editing live", itemName.c_str());
            std::string who;
            for (const auto& peer : L.peers) {
                if (!who.empty()) who += ", ";
                who += peer.display;
            }
            ui::kit::keyValueRow("Also here",
                                 who.empty() ? "no one else yet" : who.c_str());
            if (L.leaving)
                ui::kit::spinner("Leaving");
            else if (ui::kit::secondaryButton("Leave live editing"))
                plmLiveLeave(st);
        } else if (L.joining && L.remoteId == rm.id) {
            ui::kit::spinner("Joining live session");
        } else {
            dimText("Open a tracked document and pick \"Join live editing\" from "
                    "the revision badge in its feature tree \xe2\x80\x94 everyone in the session sees one "
                    "design, ordered by this server.");
        }
        if (!L.err.empty() && L.remoteId == rm.id)
            ui::kit::inlineStatus(L.err.c_str(), ui::kit::Tone::Err);
    } else if (syncing) {
        ui::kit::spinner("Syncing");
    } else {
        const bool idle = H.syncingRemote.empty();
        if (ui::kit::primaryButton("Sync now", rm.canSync && idle,
                                   !rm.canSync ? "This location does not support sync"
                                               : "Another sync is still running"))
            doTeamSync(st, rm.id);
    }
    if (!rm.canLive && !syncing && H.lastSyncRemote == rm.id && !H.lastSyncMsg.empty()) {
        ui::kit::inlineStatus(H.lastSyncMsg.c_str(),
                              H.lastSyncOk ? ui::kit::Tone::Ok : ui::kit::Tone::Err);
        for (const auto& n : H.lastSyncCopies) {
            const std::string line = "Both versions kept: " + n;
            ui::kit::inlineStatus(line.c_str(), ui::kit::Tone::Warn);
        }
    }
    ui::kit::cardEnd();
    ImGui::PopID();
}

// The "who's editing what" list — every advisory lock on the shared location.
// Locks warn, they never block (contract §6.2); expired ones stay visible but
// read as history, not presence.
void drawTeamLocks(AppState& st) {
    auto& H = g_plmHub;
    if (H.remotes.empty()) {
        dimText("Editing locks appear here once the project is shared.");
        return;
    }
    const PlmRemoteRow* me = plmTeamLockRemote();
    if (!me) {
        dimText("This shared location does not support editing locks.");
        return;
    }
    if (H.locks.empty()) {
        dimText("No one is holding an editing lock right now. Take one from the "
                "revision badge in an open document's feature tree.");
        return;
    }
    for (const auto& l : H.locks) {
        const bool live = plmLockLive(l);
        const bool mine = !me->identityUserId.empty() &&
                          l.userId == me->identityUserId;
        ImGui::PushID(l.itemId.c_str());
        plmCardBegin("##lock", false, 8.0f, 4.0f,
                     live ? (mine ? palette.accent : palette.statusWarn)
                          : palette.textDim, 0.12f);
        std::string itemName = l.itemId;
        for (const auto& it : H.items)
            if (it.itemId == l.itemId) {
                if (!it.path.empty()) itemName = it.path;
                break;
            }
        plmItemTitle(itemName);
        ui::kit::chip(live ? (mine ? "You are editing" : "Editing") : "Expired",
                      live ? (mine ? ui::kit::Tone::Ok : ui::kit::Tone::Warn)
                           : ui::kit::Tone::Neutral, /*dot=*/true);
        const std::string who = mine ? std::string("You")
                                     : (l.display.empty() ? l.userId : l.display);
        std::string sub = who + "  \xc2\xb7  since " + plmNiceTime(l.acquiredAt);
        if (!l.expiresAt.empty()) sub += "  \xc2\xb7  until " + plmNiceTime(l.expiresAt);
        dimText("%s", sub.c_str());
        if (mine && live) {
            plmActionRowBegin();
            if (ImGui::SmallButton("Release") && !H.busy) doTeamUnlock(st, l.itemId);
            plmActionRowEnd();
        }
        plmCardEnd();
        ImGui::PopID();
    }
}

}  // namespace

void plmDrawTeamPage(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsureTeam(st);
    plmEnsureItems(st);   // lock rows name items by path, not raw ids

    if (!H.remotes.empty())
        dimText("Sync exchanges saved changes with your team. If two people change the same design, "
                "both versions are kept.");
    kit::gapSection();

    if (H.teamLoading && H.remotes.empty() && H.teamErr.empty()) {
        plmSpinner("Checking shared locations");
        return;
    }
    if (!H.teamErr.empty()) {
        plmError(H.teamErr);
        if (ui::kit::secondaryButton("Try again")) {
            H.teamErr.clear();
            H.teamFetchedAt = -1.0e9;   // force the next plmEnsureTeam to refetch
        }
        return;
    }

    const float pgGap = 12 * S;
    const float colW = ImGui::GetContentRegionAvail().x >= 820 * S
        ? std::floor((ImGui::GetContentRegionAvail().x - pgGap) / 2.0f) : 0.0f;

    plmPanelBegin("##team_remotes", "Shared locations", "vendor_globe", colW);
    if (H.remotes.empty()) {
        if (ui::kit::emptyState("vendor_globe", "Not shared yet",
                "Connect a shared folder or a server you control, and everyone "
                "on the team can open, edit and sync this project.",
                "Share this project\xe2\x80\xa6"))
            openShareDialog();
    } else {
        for (const auto& rm : H.remotes) drawRemoteCard(st, rm);
        ImGui::Dummy(ImVec2(0, 2 * S));
        if (ui::kit::secondaryButton("Share another location\xe2\x80\xa6"))
            openShareDialog();
    }
    plmPanelEnd();

    if (!H.remotes.empty()) {
        if (colW > 0) ImGui::SameLine(0, pgGap);
        else kit::gapSection();
        plmPanelBegin("##team_locks", "Who's editing what", "team", colW);
        dimText("Editing locks are a courtesy signal — they warn, they never block. "
                "Take or release one from the revision badge in an open document's feature tree.");
        ImGui::Dummy(ImVec2(0, 2 * S));
        drawTeamLocks(st);
        if (H.teamLoading && !H.remotes.empty()) plmSpinner("Refreshing");
        plmPanelEnd();
    }
    drawShareProjectDialog(st);
}

// ---- Settings -----------------------------------------------------------------

void plmDrawSettingsPage(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsureSettings(st);

    if (!H.setErr.empty()) { plmError(H.setErr); return; }

    const float pgGap = 12 * S;
    const float colW = ImGui::GetContentRegionAvail().x >= 820 * S
        ? std::floor((ImGui::GetContentRegionAvail().x - pgGap) / 2.0f) : 0.0f;

    // Row 1 · left: part-number scheme
    plmPanelBegin("##set_pn", "Part-number scheme", "new_doc", colW);
    dimText("New items are numbered <prefix>-0001, <prefix>-0002, … You can always "
            "rename a number later.");
    if (H.prefixBuf[0] == '\0' && !H.partPrefix.empty())
        std::snprintf(H.prefixBuf, sizeof(H.prefixBuf), "%s", H.partPrefix.c_str());
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6 * S, 4 * S));
    ImGui::SetNextItemWidth(160 * S);
    ImGui::InputTextWithHint("##prefix", "PRJ", H.prefixBuf, sizeof(H.prefixBuf));
    ImGui::PopStyleVar();
    ImGui::SameLine();
    accentButtonColors();
    if (!H.busy && ImGui::Button("Save", ImVec2(80 * S, 0)) && H.prefixBuf[0]) {
        H.busy = true;
        nlohmann::json p = pathParam(st);
        p["prefix"] = H.prefixBuf;
        st.rpc.call("plm_scheme_set", p, [&st](const core::RpcResult& r) {
            g_plmHub.busy = false;
            std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
            st.toast(ui::ToastLevel::Success, "Part-number scheme updated");
            plmInvalidate();
        });
    }
    ImGui::PopStyleColor(3);
    plmPanelEnd();

    // Row 1 · right: AI assistance
    if (colW > 0) ImGui::SameLine(0, pgGap);
    else kit::gapSection();
    plmPanelBegin("##set_ai", "AI assistance", "health_check", colW);
    dimText("How much the assistant helps with history. Manual controls are always "
            "available. Managed lets the AI record checkpoints itself at task "
            "boundaries (no env flag needed; overrides CHUDWARE_PLM_BRIDGE).");
    struct Mode { const char* id; const char* label; };
    static const Mode kModes[] = {
        {"manual", "Manual"}, {"assisted", "Assisted"}, {"managed", "Managed"},
    };
    for (int i = 0; i < 3; ++i) {
        if (i) ImGui::SameLine();
        bool sel = (H.aiMode == kModes[i].id);
        ImGui::PushStyleColor(ImGuiCol_Button, sel
            ? ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.30f)
            : ImVec4(palette.button[0], palette.button[1], palette.button[2], 0.5f));
        if (ImGui::Button(kModes[i].label) && !H.busy && !sel) {
            H.busy = true;
            nlohmann::json p = pathParam(st);
            p["mode"] = kModes[i].id;
            st.rpc.call("plm_set_ai_mode", p, [&st](const core::RpcResult& r) {
                g_plmHub.busy = false;
                std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
                st.toast(ui::ToastLevel::Info, "Assistance level updated");
                plmInvalidate();
            });
        }
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0, 8 * S));
    dimText("Automatically record every save into project history.");
    bool ac = H.autoCommit;
    if (ImGui::Checkbox("Automatically record saves to history", &ac) && !H.busy) {
        H.busy = true;
        H.autoCommit = ac;  // optimistic — plmAutoRecordSave honors it at once
        nlohmann::json p = pathParam(st);
        p["auto_commit"] = ac;
        st.rpc.call("plm_settings_set", p, [&st, ac](const core::RpcResult& r) {
            g_plmHub.busy = false;
            std::string h;
            if (!plmOk(r, h)) {
                g_plmHub.autoCommit = !ac;
                st.toast(ui::ToastLevel::Error, h);
                return;
            }
            st.toast(ui::ToastLevel::Info,
                     ac ? "Saves will be recorded to history"
                        : "Auto-record turned off");
            plmInvalidate();
        });
    }
    plmPanelEnd();

    ImGui::Dummy(ImVec2(0, pgGap));

    plmPanelBegin("##set_org", "Access settings", "settings", colW);
    dimText("Preview only. These controls do not save permissions or change who can access this project.");
    if (ui::kit::disclosure("Preview permissions")) {
        // project visibility
        ImGui::Dummy(ImVec2(0, 2 * S));
        ImGui::TextUnformatted("Visibility");
        struct Opt { const char* id; const char* label; };
        static const Opt kVis[] = {
            {"private", "Private"}, {"team", "Team"},
            {"org", "Organization"}, {"public", "Public"},
        };
        static int s_vis = 1;  // Team
        for (int i = 0; i < 4; ++i) {
            if (i) ImGui::SameLine();
            bool sel = (s_vis == i);
            ImGui::PushStyleColor(ImGuiCol_Button, sel
                ? ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 0.30f)
                : ImVec4(palette.button[0], palette.button[1], palette.button[2], 0.5f));
            if (ImGui::Button(kVis[i].label)) s_vis = i;
            ImGui::PopStyleColor();
        }

        // default role for new members
        ImGui::Dummy(ImVec2(0, 4 * S));
        ImGui::TextUnformatted("Default role for new members");
        static const char* kRoles[] = {"Viewer", "Commenter", "Editor", "Manager"};
        static int s_role = 0;
        ImGui::SetNextItemWidth(180 * S);
        ImGui::Combo("##defrole", &s_role, kRoles, IM_ARRAYSIZE(kRoles));

        // release / edit governance
        ImGui::Dummy(ImVec2(0, 4 * S));
        ImGui::TextUnformatted("Governance");
        static bool s_reqApproval = false, s_lockOnEdit = true, s_restrictRelease = true;
        ImGui::Checkbox("Require approval before a release", &s_reqApproval);
        ImGui::Checkbox("Take an advisory lock while a document is open", &s_lockOnEdit);
        ImGui::Checkbox("Only Managers can release", &s_restrictRelease);
    }
    plmPanelEnd();

    // Row 2 · right: Team & Sync summary — the real controls live on the Team tab.
    if (colW > 0) ImGui::SameLine(0, pgGap);
    else kit::gapSection();
    plmPanelBegin("##set_team", "Team & Sync", "team", colW);
    plmEnsureTeam(st);
    if (H.remotes.empty()) {
        dimText("Connect a shared folder or server to exchange changes with teammates.");
    } else {
        dimText("%d shared location%s connected.", (int)H.remotes.size(),
                H.remotes.size() == 1 ? "" : "s");
        for (const auto& rm : H.remotes)
            ui::kit::keyValueRow(rm.name.c_str(), teamKindLabel(rm.kind));
    }
    ImGui::Dummy(ImVec2(0, 4 * S));
    if (ui::kit::secondaryButton("Open Team")) H.page = PlmPage::Team;
    plmPanelEnd();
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
        std::string h; if (!plmOk(r, h)) { st.toast(ui::ToastLevel::Error, h); return; }
        if (newTask) st.toast(ui::ToastLevel::Success, "Task added to To do");
        plmInvalidate();
    });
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
    char label[64];
    if (haveVal) std::snprintf(label, sizeof(label), "%04d-%02d-%02d", y, mo, d);
    else         std::snprintf(label, sizeof(label), "Pick a date\xe2\x80\xa6");
    if (ImGui::Button(label, ImVec2(150 * S, 0))) {
        store->SetInt(kY, y);
        store->SetInt(kM, mo);
        ImGui::OpenPopup("##cal");
    }
    ImGui::SameLine();
    if (haveVal && ImGui::SmallButton("Clear")) { buf[0] = '\0'; changed = true; }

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
        ImGui::EndPopup();
    }
    ImGui::PopID();
    return changed;
}

// Priority is conveyed by the card's own background tint (blue/yellow/red — see
// plmTintPriority), not a dot drawn over the title — the dot used to sit on top of
// wrapped title text. This just supplies the hover tooltip naming the priority;
// call it while the card's child window is still current (before plmCardEnd) so
// IsWindowHovered() covers the whole card, not a corner pixel.
void priorityDot(const std::string& pr) {
    if (!ImGui::IsWindowHovered()) return;
    std::string p = pr.empty() ? "p2" : pr;
    const char* word = p == "p0" ? "critical" : p == "p1" ? "high"
                     : p == "p3" ? "low" : "med";
    ImGui::SetTooltip("priority: %s", word);
}

static std::string s_selTask;     // selected kanban task (reveals its controls)
static std::string s_selMs;       // selected milestone row
static std::string s_selIssue2;   // selected planning-page issue row

}  // namespace

// A milestone's inline read / edit row (condensed for the right-hand column).
static void drawMilestoneRow(AppState& st, const PlmMilestoneRow& m) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    bool done = (m.status == "done");
    bool editing = (H.msEditId == m.id);
    ImGui::PushID(m.id.c_str());
    plmCardBegin("##ms", editing, 8.0f, 3.0f,
                 done ? palette.statusOk : palette.accent, 0.15f);
    if (editing) {
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(5 * S, 3 * S));
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##met", "title", H.msEditTitle, sizeof(H.msEditTitle));
        ImGui::PopStyleVar();
        plmDatePicker("##med", H.msEditDue, sizeof(H.msEditDue));
        ImGui::SameLine();
        accentButtonColors();
        if (ImGui::SmallButton("Save") && H.msEditTitle[0]) {
            nlohmann::json d = {{"title", H.msEditTitle}};
            d["due"] = H.msEditDue[0] ? H.msEditDue : "";
            planCall(st, "update", "milestone", d, m.id);
            H.msEditId.clear();
        }
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        if (ImGui::SmallButton("Cancel")) H.msEditId.clear();
    } else {
        bool sel = (s_selMs == m.id);
        // status badge + wrapping title, always visible
        ImGui::PushStyleColor(ImGuiCol_Text, done
            ? ImVec4(palette.statusOk[0], palette.statusOk[1], palette.statusOk[2], 1.0f)
            : ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 1.0f));
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(done ? "Done" : "Open");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        plmItemTitle(m.title, nullptr, /*alignFrame=*/true);
        // due date — dimmed, pinned to the right of the title row (info, always on)
        if (!m.due.empty()) {
            char due[48]; std::snprintf(due, sizeof(due), "due %s", m.due.c_str());
            float dw = ImGui::CalcTextSize(due).x;
            float rx = ImGui::GetContentRegionMax().x - dw;
            if (rx > ImGui::GetCursorPosX()) {
                ImGui::SameLine(rx);
                ImGui::AlignTextToFramePadding();
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(
                    palette.textDim[0], palette.textDim[1], palette.textDim[2], 1.0f));
                ImGui::TextUnformatted(due);
                ImGui::PopStyleColor();
            } else {
                dimText("due %s", m.due.c_str());  // narrow card: wrap to next line
            }
        }
        // admin controls — hidden until the row is selected
        if (sel) {
            plmActionRowBegin();
            if (ImGui::SmallButton("Edit")) {
                H.msEditId = m.id;
                std::snprintf(H.msEditTitle, sizeof(H.msEditTitle), "%s", m.title.c_str());
                std::snprintf(H.msEditDue, sizeof(H.msEditDue), "%s", m.due.c_str());
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(done ? "Reopen" : "Complete"))
                planCall(st, "update", "milestone", {{"status", done ? "open" : "done"}}, m.id);
            ImGui::SameLine();
            if (plmConfirmAction("remove", "Delete...", "Delete this milestone?", "Delete milestone"))
                planCall(st, "delete", "milestone", nullptr, m.id);
            plmActionRowEnd();
        }
    }
    bool msClicked = plmCardEnd();
    if (!editing && msClicked) s_selMs = (s_selMs == m.id) ? "" : m.id;
    ImGui::PopID();
}

// One issue row on the Planning page: severity + title, with visible actions —
// including "Create task", which spins the issue into a linked task so you can
// organise fixes right where you see the problems.
static void drawIssueRow(AppState& st, const PlmIssueRow& is) {
    const float S = ui::uiScale;
    (void)S;
    bool closed = (is.state == "closed");
    bool sel = (s_selIssue2 == is.id);
    ImGui::PushID(is.id.c_str());
    plmCardBegin("##is", sel, 8.0f, 3.0f, plmTintSeverity(is.severity), 0.16f);
    severityBadge(is.severity);
    ImGui::SameLine();
    plmItemTitle(closed ? "(closed) " + is.title : is.title,
                 closed ? palette.textDisabled : nullptr, /*alignFrame=*/true);
    // admin controls — hidden until the row is selected
    if (sel) {
        static const char* severity[] = {"low", "med", "high", "critical"};
        int level = 1;
        for (int i = 0; i < 4; ++i) if (is.severity == severity[i]) level = i;
        if (kit::fieldEnum("##level", "Severity", &level, severity, 4,
                kit::FieldOpts().withEnumStyle(kit::EnumStyle::Combo)))
            planCall(st, "update", "issue", {{"severity", severity[level]}}, is.id);
        plmActionRowBegin();
        accentButtonColors();
        if (ImGui::SmallButton("Create task")) {
            nlohmann::json d = {{"title", is.title},
                                {"links", nlohmann::json::array({
                                    {{"kind", "issue"}, {"id", is.id}}})}};
            planCall(st, "create", "task", d);
        }
        ImGui::PopStyleColor(3);
        ImGui::SameLine();
        if (ImGui::SmallButton(closed ? "Reopen" : "Close"))
            planCall(st, "update", "issue", {{"state", closed ? "open" : "closed"}}, is.id);
        ImGui::SameLine();
        if (plmConfirmAction("remove", "Delete...", "Delete this issue?", "Delete issue"))
            planCall(st, "delete", "issue", nullptr, is.id);
        plmActionRowEnd();
    }
    if (plmCardEnd()) s_selIssue2 = sel ? "" : is.id;
    ImGui::PopID();
}

void plmDrawPlanningPage(AppState& st) {
    auto& H = g_plmHub;
    const float S = ui::uiScale;
    plmEnsurePlanning(st);
    static const char* sections[] = {"Tasks", "Issues", "Milestones"};
    kit::segmented("##planning_sections", sections, 3, &H.planningSection);
    kit::gapSection();

    if (!H.planErr.empty()) plmError(H.planErr);

    if (H.planningSection == 1) {
        plmEnsureGit(st);
        dimText("Select an issue to change severity, close it or create a linked task.");
        static const char* kSev[] = {"low", "med", "high", "critical"};
        ui::kit::fieldEnum("##newissuesev", "Severity", &H.newIssueSev, kSev, IM_ARRAYSIZE(kSev),
                          ui::kit::FieldOpts().withEnumStyle(ui::kit::EnumStyle::Combo));
        ImGui::SetNextItemWidth(-140 * S);
        bool ienter = ImGui::InputTextWithHint("##newissue", "describe an issue\xe2\x80\xa6",
            H.newIssueTitle, sizeof(H.newIssueTitle), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SameLine();
        if ((kit::primaryButton("Add issue", H.newIssueTitle[0] && !H.busy) || ienter) &&
            H.newIssueTitle[0] && !H.busy) {
            planCall(st, "create", "issue",
                     {{"title", H.newIssueTitle}, {"severity", kSev[H.newIssueSev]}});
            H.newIssueTitle[0] = '\0';
        }
        ImGui::Dummy(ImVec2(0, 4 * S));
        // Only the item list scrolls — the header + add-row above stay pinned.
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("##isslist", ImVec2(0, 0), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NavFlattened);
        if (H.issues.empty()) dimText("No issues logged.");
        // Sort by severity (critical first) without disturbing the shared cache.
        std::vector<const PlmIssueRow*> issueView;
        issueView.reserve(H.issues.size());
        for (const auto& is : H.issues) issueView.push_back(&is);
        std::stable_sort(issueView.begin(), issueView.end(),
            [](const PlmIssueRow* a, const PlmIssueRow* b) {
                return plmSeverityRank(a->severity) < plmSeverityRank(b->severity);
            });
        for (const auto* is : issueView) drawIssueRow(st, *is);
        // GitHub issues (read-only) — surfaced here once the project's git repo is
        // connected. "Create task" converts one into a native, linkable task.
        if (!H.gitIssues.empty()) {
            ImGui::Dummy(ImVec2(0, 4 * S));
            ImGui::PushStyleColor(ImGuiCol_Text,
                ImVec4(palette.textDim[0], palette.textDim[1], palette.textDim[2], 1.0f));
            ImGui::TextUnformatted("From GitHub");
            ImGui::PopStyleColor();
            for (const auto& gi : H.gitIssues) {
                ImGui::PushID(("ghi" + std::to_string(gi.number)).c_str());
                plmCardBegin("##ghis", false, 8.0f, 3.0f, palette.accent, 0.14f);
                ImGui::PushStyleColor(ImGuiCol_Text,
                    ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 1.0f));
                ImGui::AlignTextToFramePadding();
                ImGui::Text("#%d", gi.number);
                ImGui::PopStyleColor();
                ImGui::SameLine();
                plmItemTitle(gi.title, nullptr, /*alignFrame=*/true);
                plmActionRowBegin();
                accentButtonColors();
                if (ImGui::SmallButton("Create task")) {
                    planCall(st, "create", "task", {{"title", gi.title}});
                }
                ImGui::PopStyleColor(3);
                plmActionRowEnd();
                plmCardEnd();
                ImGui::PopID();
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }
    if (H.planningSection == 2) {
        dimText("Set a target date. Select a milestone to edit it or mark it complete.");
        static char s_msTitle[160] = {};
        static char s_msDue[32] = {};
        ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##msTitle", "Milestone name", s_msTitle, sizeof(s_msTitle));
        plmDatePicker("##msDue", s_msDue, sizeof(s_msDue));
        ImGui::SameLine();
        if (kit::primaryButton("Add milestone", s_msTitle[0] && !H.busy) && s_msTitle[0]) {
            nlohmann::json d = {{"title", s_msTitle}};
            if (s_msDue[0]) d["due"] = s_msDue;
            planCall(st, "create", "milestone", d);
            s_msTitle[0] = '\0'; s_msDue[0] = '\0';
        }
        ImGui::Dummy(ImVec2(0, 4 * S));
        // Only the item list scrolls — the header + add-row above stay pinned.
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("##mslist", ImVec2(0, 0), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NavFlattened);
        if (H.milestones.empty()) dimText("No milestones yet.");
        for (const auto& m : H.milestones) drawMilestoneRow(st, m);
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    dimText("Select a task to move it to another column.");
    static int s_newTaskPri = 1;                        // default med
    static const char* kPriWord[] = {"low", "med", "high", "critical"};
    static const char* kPriCode[] = {"p3", "p2", "p1", "p0"};
    ui::kit::fieldEnum("##ntpri", "Priority", &s_newTaskPri, kPriWord, IM_ARRAYSIZE(kPriWord),
                      ui::kit::FieldOpts().withEnumStyle(ui::kit::EnumStyle::Combo));
    ImGui::SetNextItemWidth(-140 * S);
    bool enter = ImGui::InputTextWithHint("##newtask", "new task title\xe2\x80\xa6",
        H.newTaskTitle, sizeof(H.newTaskTitle), ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if ((kit::primaryButton("Add task", H.newTaskTitle[0] && !H.busy) || enter) &&
        H.newTaskTitle[0] && !H.busy) {
        planCall(st, "create", "task",
                 {{"title", H.newTaskTitle}, {"priority", kPriCode[s_newTaskPri]}});
        H.newTaskTitle[0] = '\0';
    }
    ImGui::Spacing();

    // kanban columns — bordered, scrollable boxes so cards stay contained inside
    // their column instead of spilling past the bottom. Each column scrolls
    // independently when it fills up; the boxes are sized to the remaining page
    // height so they feel like a real board.
    struct Col { const char* id; const char* label; };
    static const Col kCols[] = {
        {"todo", "To do"}, {"doing", "In progress"}, {"done", "Done"}, {"blocked", "Blocked"},
    };
    const float gap = 10 * S;
    const float space = ImGui::GetContentRegionAvail().x;
    const int across = space >= 960 * S ? 4 : space >= 480 * S ? 2 : 1;
    const float colW = std::floor((space - gap * (across - 1)) / across);
    const float colH = std::max(165 * S, ImGui::GetContentRegionAvail().y / (4 / across)
                              - ImGui::GetTextLineHeightWithSpacing() - gap);

    for (int ci = 0; ci < 4; ++ci) {
        const auto& col = kCols[ci];
        if (ci % across) ImGui::SameLine(0, gap);
        ImGui::BeginGroup();
        ImGui::PushStyleColor(ImGuiCol_Text,
            ImVec4(palette.accent[0], palette.accent[1], palette.accent[2], 1.0f));
        ImGui::TextUnformatted(col.label);
        ImGui::PopStyleColor();

        ImGui::PushID(ci);
        ImVec2 cp0 = ImGui::GetCursorScreenPos();
        ui::glassBackground(ImGui::GetWindowDrawList(), cp0,
                            ImVec2(cp0.x + colW, cp0.y + colH), 10.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10 * S);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8 * S, 8 * S));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        ImGui::BeginChild("##col", ImVec2(colW, colH), ImGuiChildFlags_Borders);

        // Tasks in this column, highest priority first. Sort a local pointer view —
        // never reorder H.allTasks (a shared cache other pages read).
        std::vector<const PlmTaskRow*> colTasks;
        for (const auto& t : H.allTasks)
            if (t.status == col.id) colTasks.push_back(&t);
        std::stable_sort(colTasks.begin(), colTasks.end(),
            [](const PlmTaskRow* a, const PlmTaskRow* b) {
                return plmPriorityRank(a->priority) < plmPriorityRank(b->priority);
            });

        for (const auto* tp : colTasks) {
            const auto& t = *tp;
            ImGui::PushID(t.id.c_str());
            bool sel = (s_selTask == t.id);
            plmCardBegin("##task", sel, 8.0f, 6.0f, plmTintPriority(t.priority), 0.32f);

            // Title wraps to the card width so the card auto-grows (AutoResizeY) to
            // fit a long title instead of clipping it to one line.
            plmItemTitle(t.title);
            // Priority is the card's background tint; hovering anywhere on the card
            // names it in a tooltip instead of drawing a dot over the title.
            priorityDot(t.priority);
            if (!t.assignee.empty()) dimText("@%s", t.assignee.c_str());

            if (sel) {
                const char* labels[] = {kCols[0].label, kCols[1].label, kCols[2].label, kCols[3].label};
                int status = ci;
                ImGui::BeginDisabled(H.busy);
                if (kit::fieldEnum("##status", "Move to", &status, labels, 4,
                        kit::FieldOpts().withEnumStyle(kit::EnumStyle::Combo)))
                    planCall(st, "update", "task", {{"status", kCols[status].id}}, t.id);
                ImGui::EndDisabled();
                if (plmConfirmAction("remove", "Delete task...", "Delete this task?", "Delete task"))
                    planCall(st, "delete", "task", nullptr, t.id);
            }
            if (plmCardEnd()) s_selTask = sel ? "" : t.id;
            ImGui::PopID();
        }
        if (colTasks.empty()) dimText("Nothing here yet.");

        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
        ImGui::PopID();
        ImGui::EndGroup();
    }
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
