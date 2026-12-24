// Dear ImGui's own imgui_widgets.cpp, compiled with this app's control shapes.
//
// Stock ImGui hard-codes a few looks that no ImGuiStyle value can change: menu, list and tree
// highlights are square slabs that touch both edges of their window, open/closed arrows are solid
// triangles, a combo ends in a grey block holding one, and check boxes and radio buttons are as
// tall as a text field. Every raw ImGui:: call in the app inherited them, so the same control
// looked one way through ui::kit and another way without it.
//
// This file replaces imgui_widgets.cpp in the app's source list (host/CMakeLists.txt). It adds no
// API: ImGui::BeginMenu, Selectable, TreeNode, Button, Combo, Checkbox and RadioButton keep their
// signatures, ids, hit boxes and return values, and only paint differently.
#define IMGUI_DEFINE_MATH_OPERATORS
#include "imgui.h"
#include "imgui_internal.h"

#include "ui/metrics.h"
#include "ui_theme.h"

#include <cstring>

namespace {

constexpr float kPressedLift  = 0.35f;  // controlFace lift of a held button or an open combo
constexpr float kPopupInsetDp = 4.0f;   // gap between a menu row's highlight and the menu's edge
constexpr float kArrowEm      = 0.25f;  // chevron half-size, in font sizes
constexpr float kDimInkA      = 0.62f;  // chevron of a combo, relative to its text
constexpr float kMarkRoundDp  = 4.0f;   // check box corner
constexpr float kMarkInset    = 0.22f;  // check mark inset inside its box
constexpr float kDotFrac      = 0.24f;  // radio dot radius / box size

ImVec4 role(const float c[4], float alphaMul = 1.0f) {
    return ImVec4(c[0], c[1], c[2], c[3] * alphaMul);
}
bool isRole(ImU32 fill, const float c[4]) {   // same color at any alpha (disabled, faded)
    return ((fill ^ ImGui::ColorConvertFloat4ToU32(role(c))) & ~IM_COL32_A_MASK) == 0;
}
bool inert() { return (GImGui->CurrentItemFlags & ImGuiItemFlags_Disabled) != 0; }

// The rounded highlight behind a hovered or selected menu row, list row or tree row.
void rowHighlight(ImVec2 mn, ImVec2 mx, ImU32 fill) {
    if ((fill & IM_COL32_A_MASK) == 0) return;
    const ImGuiContext& g      = *GImGui;
    const ImGuiWindow*  window = g.CurrentWindow;
    const float         hair   = ui::metrics::stroke(1.0f);
    if (window->Flags & ImGuiWindowFlags_Popup) {
        // A row that spans its menu keeps one even margin on both sides, so the highlight sits
        // inside the menu's rounded outline at any item spacing.
        const ImRect inner = window->InnerRect;
        const float  reach = window->WindowPadding.x + hair;
        const float  inset = ui::metrics::px(kPopupInsetDp);
        if (mn.x - inner.Min.x <= reach && inner.Max.x - mx.x <= reach) {
            mn.x = inner.Min.x + inset;
            mx.x = inner.Max.x - inset;
        }
    }
    // Rows are padded by half the item spacing so that they touch. Keep a hairline between two
    // highlighted neighbours, and pull an edge the window would cut off back into view so that
    // all four corners stay round.
    mn.y += hair;
    mx.y -= hair;
    const ImVec2 cmn  = window->DrawList->GetClipRectMin(), cmx = window->DrawList->GetClipRectMax();
    const ImVec2 slop = g.Style.ItemSpacing + ImVec2(hair, hair);
    if (mn.x < cmn.x && cmn.x - mn.x <= slop.x) mn.x = cmn.x;
    if (mx.x > cmx.x && mx.x - cmx.x <= slop.x) mx.x = cmx.x;
    if (mn.y < cmn.y && cmn.y - mn.y <= slop.y) mn.y = cmn.y;
    if (mx.y > cmx.y && mx.y - cmx.y <= slop.y) mx.y = cmx.y;
    if (mx.x <= mn.x || mx.y <= mn.y) return;
    window->DrawList->AddRectFilled(mn, mx, fill,
                                    ImMin(g.Style.FrameRounding, (mx.y - mn.y) * 0.5f));
}

void themedRenderFrame(ImVec2 mn, ImVec2 mx, ImU32 fill, bool borders = true, float rounding = 0.0f) {
    if (!borders && rounding == 0.0f) {
        rowHighlight(mn, mx, fill);
        return;
    }
    // A plain button gets the same raised face as ui::kit::secondaryButton. One that a caller
    // recolored (toolbar, link, danger) or drew without an edge keeps what it asked for.
    const ui::Palette& p    = ui::palette;
    const bool         held = isRole(fill, p.buttonActive);
    if (borders && GImGui->Style.FrameBorderSize > 0.0f && (fill & IM_COL32_A_MASK) != 0 &&
        (held || isRole(fill, p.button) || isRole(fill, p.buttonHovered))) {
        ui::controlFace(GImGui->CurrentWindow->DrawList, mn, mx, fill, ui::controlBorderU32(),
                        rounding, inert() ? 0.0f : held ? kPressedLift : 1.0f);
        return;
    }
    // So does a solid accent button; a translucent accent is a tinted toggle and stays flat.
    if (borders && (fill >> IM_COL32_A_SHIFT) >= 0xE0 && (isRole(fill, p.accent) || isRole(fill, p.accentDim))) {
        ui::controlFace(GImGui->CurrentWindow->DrawList, mn, mx, fill,
                        ImGui::GetColorU32(role(p.accentDim)), rounding);
        return;
    }
    ImGui::RenderFrame(mn, mx, fill, borders, rounding);
}

void themedRenderArrow(ImDrawList* dl, ImVec2 pos, ImU32 col, ImGuiDir dir, float scale = 1.0f) {
    const float em  = GImGui->FontSize;
    const float ang = dir == ImGuiDir_Down ? IM_PI * 0.5f
                    : dir == ImGuiDir_Left ? IM_PI
                    : dir == ImGuiDir_Up   ? -IM_PI * 0.5f : 0.0f;
    // The stock center, so the arrow stays where the layout reserved room for it.
    ui::chevron(dl, ImVec2(pos.x + em * 0.5f, pos.y + em * 0.5f * scale),
                em * kArrowEm * ImMax(scale, 0.85f), ang, col);
}

// Shared input handling of a check box / radio button whose mark is one text line tall.
struct Mark {
    bool   visible = false, hovered = false, held = false, pressed = false;
    ImRect box;
    ImVec2 text;
};

}  // namespace

// The stock bodies compile under these names, and the app's versions below call or replace them.
namespace ImGui {
bool BeginComboStock(const char* label, const char* preview, ImGuiComboFlags flags);
bool ComboStock(const char* label, int* current_item, const char* const items[], int items_count,
                int popup_max_height_in_items);
bool ComboStock(const char* label, int* current_item, const char* items_separated_by_zeros,
                int popup_max_height_in_items);
bool ComboStock(const char* label, int* current_item,
                const char* (*getter)(void* user_data, int idx), void* user_data, int items_count,
                int popup_max_height_in_items);
#ifndef IMGUI_DISABLE_OBSOLETE_FUNCTIONS
bool ComboStock(const char* label, int* current_item,
                bool (*old_callback)(void* user_data, int idx, const char** out_text),
                void* user_data, int items_count, int popup_max_height_in_items);
#endif
bool CheckboxStock(const char* label, bool* v);
bool RadioButtonStock(const char* label, bool active);
bool RadioButtonStock(const char* label, int* v, int v_button);
}  // namespace ImGui

#define RenderFrame themedRenderFrame
#define RenderArrow themedRenderArrow
#define BeginCombo  BeginComboStock
#define Combo       ComboStock
#define Checkbox    CheckboxStock
#define RadioButton RadioButtonStock
#include "imgui_widgets.cpp"
#undef RenderFrame
#undef RenderArrow
#undef BeginCombo
#undef Combo
#undef Checkbox
#undef RadioButton

// ---- combo --------------------------------------------------------------------------------------
bool ImGui::BeginCombo(const char* label, const char* preview, ImGuiComboFlags flags) {
    constexpr ImGuiComboFlags kOwnLook = ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_NoPreview |
                                         ImGuiComboFlags_CustomPreview;
    ImGuiWindow* window = GetCurrentWindow();
    if (window->SkipItems || (flags & kOwnLook)) return BeginComboStock(label, preview, flags);

    ImGuiContext&     g  = *GImGui;
    const ImGuiStyle& st = g.Style;
    ImDrawList*       dl = window->DrawList;
    const ImVec2      p0 = window->DC.CursorPos;
    const float       h  = GetFrameHeight();
    if (!preview) preview = "";
    const float w = (flags & ImGuiComboFlags_WidthFitPreview)
                        ? h + CalcTextSize(preview, nullptr, true).x + st.FramePadding.x * 2.0f
                        : CalcItemWidth();
    const ImVec2 p1(p0.x + w, p0.y + h);
    const ImU32  rest = GetColorU32(ImGuiCol_FrameBg), hot = GetColorU32(ImGuiCol_FrameBgHovered);
    const ImU32  down = GetColorU32(ImGuiCol_FrameBgActive), ink = GetColorU32(ImGuiCol_Text);
    const ImU32  edge = st.FrameBorderSize > 0.0f ? GetColorU32(ImGuiCol_Border) : 0;
    const bool   off  = inert();

    // Stock input, popup and label; the frame itself is drawn clear and painted afterwards.
    const ImGuiID id = window->GetID(label);
    SetNextItemWidth(w);
    const ImVec4 clear(0.0f, 0.0f, 0.0f, 0.0f);
    PushStyleColor(ImGuiCol_FrameBg, clear);
    PushStyleColor(ImGuiCol_FrameBgHovered, clear);
    PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    const bool open = BeginComboStock(
        label, "", (flags & ~ImGuiComboFlags_WidthFitPreview) | ImGuiComboFlags_NoArrowButton);
    PopStyleVar();
    PopStyleColor(2);

    ui::controlFace(dl, p0, p1, open ? down : g.HoveredId == id ? hot : rest, edge,
                    st.FrameRounding, off ? 0.0f : open ? kPressedLift : 1.0f);
    const float  textX = p0.x + st.FramePadding.x;
    const ImVec2 textEnd(ImMax(textX, p1.x - h), p1.y);
    const ImVec2 size = CalcTextSize(preview);
    if (textEnd.x > textX)
        RenderTextEllipsis(dl, ImVec2(textX, p0.y + st.FramePadding.y), textEnd, textEnd.x, textEnd.x,
                           preview, nullptr, &size);
    const ImU32 dim = (ink & ~IM_COL32_A_MASK) |
                      ((ImU32)((float)((ink >> IM_COL32_A_SHIFT) & 0xFF) * kDimInkA) << IM_COL32_A_SHIFT);
    ui::chevron(dl, ImVec2(p1.x - h * 0.5f, p0.y + h * 0.5f), h * 0.16f, IM_PI * 0.5f, dim);
    return open;
}

bool ImGui::Combo(const char* label, int* current_item,
                  const char* (*getter)(void* user_data, int idx), void* user_data, int items_count,
                  int popup_max_height_in_items) {
    ImGuiContext& g       = *GImGui;
    const char*   preview = *current_item >= 0 && *current_item < items_count
                                ? getter(user_data, *current_item) : nullptr;
    if (popup_max_height_in_items != -1 &&
        !(g.NextWindowData.Flags & ImGuiNextWindowDataFlags_HasSizeConstraint)) {
        SetNextWindowSizeConstraints(
            ImVec2(0.0f, 0.0f),
            ImVec2(FLT_MAX, CalcMaxPopupHeightFromItemCount(popup_max_height_in_items)));
    }
    if (!BeginCombo(label, preview, ImGuiComboFlags_None)) return false;
    bool changed = false;
    for (int i = 0; i < items_count; ++i) {
        const char* text = getter(user_data, i);
        PushID(i);
        const bool selected = i == *current_item;
        if (Selectable(text ? text : "*Unknown item*", selected) && !selected) {
            *current_item = i;
            changed       = true;
        }
        if (selected) SetItemDefaultFocus();
        PopID();
    }
    EndCombo();
    if (changed) MarkItemEdited(g.LastItemData.ID);
    return changed;
}
bool ImGui::Combo(const char* label, int* current_item, const char* const items[], int items_count,
                  int popup_max_height_in_items) {
    return Combo(label, current_item, Items_ArrayGetter, (void*)items, items_count,
                 popup_max_height_in_items);
}
bool ImGui::Combo(const char* label, int* current_item, const char* items_separated_by_zeros,
                  int popup_max_height_in_items) {
    int count = 0;
    for (const char* p = items_separated_by_zeros; *p; p += std::strlen(p) + 1) ++count;
    return Combo(label, current_item, Items_SingleStringGetter, (void*)items_separated_by_zeros, count,
                 popup_max_height_in_items);
}

// ---- check box and radio button --------------------------------------------------------------------
static Mark markItem(const char* label, ImGuiID id) {
    Mark              m;
    const ImGuiStyle& st   = GImGui->Style;
    const ImVec2      pos  = ImGui::GetCurrentWindow()->DC.CursorPos;
    const ImVec2      text = ImGui::CalcTextSize(label, nullptr, true);
    const float       box = GImGui->FontSize, h = text.y + st.FramePadding.y * 2.0f;
    const float       gap = text.x > 0.0f ? ui::metrics::U(2.0f) + text.x : 0.0f;
    const ImRect      bb(pos, pos + ImVec2(box + gap, h));
    ImGui::ItemSize(bb, st.FramePadding.y);
    m.visible = ImGui::ItemAdd(bb, id);
    m.box.Min = ImVec2(pos.x, pos.y + (h - box) * 0.5f);
    m.box.Max = m.box.Min + ImVec2(box, box);
    m.text    = ImVec2(m.box.Max.x + ui::metrics::U(2.0f), pos.y + st.FramePadding.y);
    if (!m.visible) return m;
    m.pressed = ImGui::ButtonBehavior(bb, id, &m.hovered, &m.held);
    ImGui::RenderNavCursor(bb, id);
    if (text.x > 0.0f) ImGui::RenderText(m.text, label);
    return m;
}
static void markFace(const Mark& m, bool on, float rounding) {
    const ui::Palette& p = ui::palette;
    const ImU32 fill = on ? ImGui::GetColorU32(role(p.accent))
                          : ImGui::GetColorU32(m.held && m.hovered ? ImGuiCol_FrameBgActive
                                               : m.hovered         ? ImGuiCol_FrameBgHovered
                                                                   : ImGuiCol_FrameBg);
    ui::controlFace(GImGui->CurrentWindow->DrawList, m.box.Min, m.box.Max, fill,
                    on ? ImGui::GetColorU32(role(p.accentDim)) : ui::controlBorderU32(), rounding,
                    inert() || m.held ? 0.0f : 1.0f);
}
static ImU32 markInk() { return ImGui::GetColorU32(ui::maxContrastTextOn(role(ui::palette.accent))); }

bool ImGui::Checkbox(const char* label, bool* v) {
    ImGuiWindow* window = GetCurrentWindow();
    if (window->SkipItems) return false;
    ImGuiContext& g     = *GImGui;
    const ImGuiID id    = window->GetID(label);
    const Mark    m     = markItem(label, id);
    const bool    mixed = (g.LastItemData.ItemFlags & ImGuiItemFlags_MixedValue) != 0;
    if (m.pressed) {
        *v = !*v;
        MarkItemEdited(id);
    }
    if (m.visible) {
        markFace(m, *v || mixed, ui::metrics::rounding(kMarkRoundDp));
        const float in = m.box.GetWidth() * kMarkInset;
        if (mixed)
            window->DrawList->AddLine(ImVec2(m.box.Min.x + in, m.box.GetCenter().y),
                                      ImVec2(m.box.Max.x - in, m.box.GetCenter().y), markInk(),
                                      ui::metrics::stroke(2.0f));
        else if (*v)
            RenderCheckMark(window->DrawList, m.box.Min + ImVec2(in, in), markInk(),
                            m.box.GetWidth() - in * 2.0f);
    }
    if (g.LogEnabled) LogRenderedText(&m.text, mixed ? "[~]" : *v ? "[x]" : "[ ]");
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Checkable |
                                               (*v ? ImGuiItemStatusFlags_Checked : 0));
    return m.pressed;
}

bool ImGui::RadioButton(const char* label, bool active) {
    ImGuiWindow* window = GetCurrentWindow();
    if (window->SkipItems) return false;
    ImGuiContext& g  = *GImGui;
    const ImGuiID id = window->GetID(label);
    const Mark    m  = markItem(label, id);
    if (m.pressed) MarkItemEdited(id);
    if (m.visible) {
        const float box = m.box.GetWidth();
        markFace(m, active, box * 0.5f);
        if (active) window->DrawList->AddCircleFilled(m.box.GetCenter(), box * kDotFrac, markInk());
    }
    if (g.LogEnabled) LogRenderedText(&m.text, active ? "(x)" : "( )");
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags);
    return m.pressed;
}
bool ImGui::RadioButton(const char* label, int* v, int v_button) {
    const bool pressed = RadioButton(label, *v == v_button);
    if (pressed) *v = v_button;
    return pressed;
}
