// Interwebz-style chrome widgets — clean-room Chudware port (Liquid Glass v2 tokens).
// Geometry rewritten against ui::palette / uiScale.
// Zero global ImGui style mutation; zero hardcoded RGB outside palette helpers.
#include "interwebz.h"

#include "imgui_internal.h"

#include "../../ui_theme.h"

namespace ui {
namespace {

static ImU32 colU32(const float f[4]) { return Palette::toU32(f); }

static ImVec4 colV4(const float f[4]) {
    return ImVec4(f[0], f[1], f[2], f[3]);
}

// ---- Two-column state -------------------------------------------------------

struct TwoColState {
    float gap = 0.f;
    float col_w = 0.f;
    float avail_x = 0.f;
    bool stack = false;
};
static TwoColState s_twoCol;

}  // namespace

// =============================================================================
// Public API
// =============================================================================

bool InterwebzGroupBegin(const char* id, const char* title, ImVec2 size) {
    const float S = ui::uiScale;

    if (title && title[0]) {
        // Same face as the Settings section headers (accent caption, no rule, a gap above it),
        // so these editor columns read as sections of the same page.
        ImGui::Dummy(ImVec2(0, 6.0f * S));
        ImGui::PushStyleColor(ImGuiCol_Text, colV4(palette.accent));
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, 4.0f * S));
    }

    ui::pushGlassChildStyle(8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * S, 12.0f * S));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * S, 8.0f * S));

    return ImGui::BeginChild(id, size, ImGuiChildFlags_Borders);
}

void InterwebzGroupEnd() {
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ui::popGlassChildStyle();
}

void InterwebzTwoColumnBegin(float gap_dp) {
    const float S = ui::uiScale;
    s_twoCol.gap = gap_dp * S;
    s_twoCol.avail_x = ImGui::GetContentRegionAvail().x;
    s_twoCol.stack = (s_twoCol.avail_x < 520.0f * S);

    if (s_twoCol.stack)
        s_twoCol.col_w = s_twoCol.avail_x;
    else
        s_twoCol.col_w = (s_twoCol.avail_x - s_twoCol.gap) * 0.5f;

    ImGui::BeginGroup();
    // Items keep a 56dp right margin inside each column.
    ImGui::PushItemWidth(ImMax(40.0f * S, s_twoCol.col_w - 56.0f * S));
}

void InterwebzTwoColumnNext() {
    const float S = ui::uiScale;
    ImGui::PopItemWidth();
    ImGui::EndGroup();

    if (s_twoCol.stack)
        ImGui::Dummy(ImVec2(0, 10.0f * S));
    else
        ImGui::SameLine(0.0f, s_twoCol.gap);

    ImGui::BeginGroup();
    ImGui::PushItemWidth(ImMax(40.0f * S, s_twoCol.col_w - 56.0f * S));
}

void InterwebzTwoColumnEnd() {
    ImGui::PopItemWidth();
    ImGui::EndGroup();
}

void InterwebzKeyValueRow(const char* key, const char* value) {
    const float S = ui::uiScale;
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems) return;

    const float avail = ImGui::GetContentRegionAvail().x;
    const ImVec2 ksz = ImGui::CalcTextSize(key ? key : "");
    const ImVec2 vsz = ImGui::CalcTextSize(value ? value : "");
    const float h = ImMax(ksz.y, vsz.y) + 4.0f * S;
    const ImVec2 pos = window->DC.CursorPos;
    const ImRect bb(pos, ImVec2(pos.x + avail, pos.y + h));

    // Unique id per key so multiple rows coexist.
    ImGui::PushID(key ? key : "##iz_kv");
    const ImGuiID id = window->GetID("##row");
    ImGui::ItemSize(bb);
    ImGui::ItemAdd(bb, id);
    ImGui::PopID();

    ImDrawList* dl = window->DrawList;
    if (key)
        dl->AddText(ImVec2(pos.x, pos.y + (h - ksz.y) * 0.5f), colU32(palette.text), key);
    if (value) {
        const float vx = pos.x + avail - vsz.x;
        dl->AddText(ImVec2(vx, pos.y + (h - vsz.y) * 0.5f), colU32(palette.textDim), value);
    }
}

}  // namespace ui
