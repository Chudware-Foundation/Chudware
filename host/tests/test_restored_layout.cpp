// A window minimized on Windows reports a 0x0 size. The pinned left column must come back from
// that at the width the user gave it (real ImGui context, no window and no GL).
#include <algorithm>
#include <cstdio>

#define IMGUI_ENABLE_TEST_ENGINE
#include "imgui.h"
#include "imgui_internal.h"
#include "ui/minimized_display.h"

// The build compiles ImGui with the UI audit's item hooks (host/CMakeLists.txt); unused here.
void ImGuiTestEngineHook_ItemAdd(ImGuiContext*, ImGuiID, const ImRect&, const ImGuiLastItemData*) {}
void ImGuiTestEngineHook_ItemInfo(ImGuiContext*, ImGuiID, const char*, ImGuiItemStatusFlags) {}
void ImGuiTestEngineHook_Log(ImGuiContext*, const char*, ...) {}
const char* ImGuiTestEngine_FindItemDebugLabel(ImGuiContext*, ImGuiID) { return nullptr; }

namespace {

// One frame of a column that limits its width the way drawLeftPane (ui/layout.cpp) does.
float columnFrame(float displayW, float displayH, ImVec2& last, float setWidth = 0.0f) {
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    io.DisplaySize = ImVec2(displayW, displayH);   // what the platform backend reports
    ui::keepDisplaySizeWhileMinimized(io, last);
    ImGui::NewFrame();
    const float band = ImGui::GetMainViewport()->Size.x;
    const float minW = 250.0f;
    const float maxW = std::max(minW + 40.0f, std::min(560.0f, band * 0.42f));
    ImGui::SetNextWindowSize(ImVec2(320.0f, 400.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(minW, 400.0f), ImVec2(maxW, 400.0f));
    ImGui::Begin("Column", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize);
    if (setWidth > 0.0f) ImGui::SetWindowSize(ImVec2(setWidth, 400.0f));
    const float width = ImGui::GetWindowWidth();
    ImGui::End();
    ImGui::Render();
    return width;
}

}  // namespace

int main() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

    int failures = 0;
    ImVec2 last;
    columnFrame(1920.0f, 1128.0f, last);
    columnFrame(1920.0f, 1128.0f, last, 500.0f);   // the user drags the column wider
    const float before = columnFrame(1920.0f, 1128.0f, last);
    columnFrame(0.0f, 0.0f, last);                 // minimized
    columnFrame(0.0f, 0.0f, last);
    const float after = columnFrame(1920.0f, 1128.0f, last);
    std::printf("column width before minimizing %.0f, after restoring %.0f\n", before, after);
    if (before != 500.0f || after != before) {
        std::printf("FAIL minimizing changed the column width\n");
        ++failures;
    }

    // A real resize is never overridden.
    columnFrame(1280.0f, 720.0f, last);
    if (io.DisplaySize.x != 1280.0f || io.DisplaySize.y != 720.0f) {
        std::printf("FAIL a real size was replaced\n");
        ++failures;
    }

    ImGui::DestroyContext();
    std::printf("%s\n", failures ? "test_restored_layout FAILED" : "test_restored_layout ok");
    return failures ? 1 : 0;
}
