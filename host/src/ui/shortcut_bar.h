#pragma once
// Chudware 'S' shortcut bar (C25).
// Press 'S' while the viewport is hovered (and no text input is active) →
// a small floating toolbar appears at the mouse position with context-aware commands.
// Parts, assemblies, 2D sketches and 3D sketches each have their own set.
#include "imgui.h"

struct AppState;

namespace ui {

enum class ShortcutContext { Model, Assembly, Sketch2d, Sketch3d };

class ShortcutBar {
public:
    // Call every frame while viewport is hovered.
    // context: part, assembly, 2D sketch, or 3D sketch.
    // vr0/vr1: viewport image rect in screen coords (for clamping).
    void update(AppState& st, bool imgHovered, ShortcutContext context, ImVec2 vr0, ImVec2 vr1);
    void draw(AppState& st, ShortcutContext context);

    bool visible() const { return m_visible; }

private:
    int    m_columns = 1;
    bool   m_visible  = false;
    ImVec2 m_pos      = {0, 0};   // top-left of the bar (clamped inside viewport)

    void dismiss() { m_visible = false; }
};

}  // namespace ui
