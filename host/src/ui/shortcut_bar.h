#pragma once
// Chudware 'S' shortcut bar (C25).
// Press 'S' while the viewport is hovered (and no text input is active) →
// a small floating toolbar appears at the mouse position with context-aware commands.
// Model mode: sketch_new, extrude_boss, extrude_cut, revolve_boss, fillet, chamfer.
// 2D and 3D sketches each have their own tools.
#include "imgui.h"

struct AppState;

namespace ui {

enum class ShortcutContext { Model, Sketch2d, Sketch3d };

class ShortcutBar {
public:
    // Call every frame while viewport is hovered.
    // context: model, 2D sketch, or 3D sketch.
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
