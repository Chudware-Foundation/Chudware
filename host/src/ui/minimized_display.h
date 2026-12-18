#pragma once
#include "imgui.h"

namespace ui {

// Windows reports a 0x0 client area while a window is minimized. The loop still builds frames
// then, and a frame laid out in no space clamps the resizable columns to their minimum width,
// which ImGui keeps and saves. Lay out minimized frames at the last real size instead. Call
// between the platform backend's NewFrame and ImGui::NewFrame; `last` is the caller's memory.
inline void keepDisplaySizeWhileMinimized(ImGuiIO& io, ImVec2& last) {
    if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f)
        last = io.DisplaySize;
    else if (last.x > 0.0f && last.y > 0.0f)
        io.DisplaySize = last;
}

}  // namespace ui
