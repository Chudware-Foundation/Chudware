// A warning that reads "311." at the end of one line and "5 MPa" on the next looks like 311 MPa.
// Wrapping must keep a number whole at every width that has room for it.
#include <cctype>
#include <cstdio>
#include <cstring>

#define IMGUI_ENABLE_TEST_ENGINE
#include "imgui.h"
#include "imgui_internal.h"

// The build compiles ImGui with the UI audit's item hooks (host/CMakeLists.txt); unused here.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID, const ImRect&, const ImGuiLastItemData*) {}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID, const char*, ImGuiItemStatusFlags) {}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }

int main() {
    ImFontAtlas atlas;
    ImFont*     font = atlas.AddFontDefault();
    atlas.Build();

    const char* text  = "The highest stress is 311.5 MPa, after 1,234,567 cycles.Next,one";
    const char* end   = text + std::strlen(text);
    const float room  = font->CalcTextSizeA(font->FontSize, FLT_MAX, 0.0f, "1,234,567").x;
    int         split = 0, afterPoint = 0;
    for (float width = room + 1.0f; width < 6.0f * room; width += 1.0f) {
        for (const char* line = text; line < end;) {
            const char* stop = font->CalcWordWrapPositionA(1.0f, line, end, width);
            if (stop < end && std::isdigit(static_cast<unsigned char>(*stop)) && stop[-1] != ' ') {
                std::printf("width %.0f splits a number: \"%.*s|%s\"\n", width, int(stop - line), line, stop);
                ++split;
            }
            afterPoint += stop < end && (stop[-1] == '.' || stop[-1] == ',') && std::isalpha(static_cast<unsigned char>(*stop));
            for (line = stop; line < end && *line == ' ';) ++line;
        }
    }
    if (afterPoint == 0) std::printf("a line can no longer end between a full stop and a word\n");
    return split != 0 || afterPoint == 0;
}
