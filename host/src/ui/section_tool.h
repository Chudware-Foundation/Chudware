#pragma once
// Chudware Section View: up to 3 cuts at once; what is left is what every cut keeps.
// Each cut has a plane, a position, a side, and an arrow to drag in the view. The panel hangs
// under the view toolbar, folds up to its title row, and its X (or Esc over the view) ends it.
// The renderer owns the actual clip + cap (Renderer::setSectionPlanes).
#include "imgui.h"
#include "imgui_internal.h"  // ImRect

#include "../vec_math.h"

struct AppState;
class Renderer;

namespace ui {

class SectionTool {
public:
    // Starts a section, unfolds its panel, or ends it.
    void toggle(AppState& st);
    bool active() const { return m_active; }

    // `room` is the free part of the view under the toolbar; the panel takes its top-right corner.
    void updateAndDraw(AppState& st, Renderer& renderer, bool imgHovered, bool inSketch,
                       ImVec2 vr0, ImVec2 vr1, const ImRect& room);

    // The mouse is on a cut's arrow: the canvas leaves the press to it.
    bool overArrow(ImVec2 mouse) const { return arrowAt(mouse) >= 0; }
    // The first cut's arrow on screen, for scenarios.
    bool arrow(ImVec2& tail, ImVec2& head) const {
        tail = m_cuts[0].tail;
        head = m_cuts[0].head;
        return m_active && m_cuts[0].arrowOn;
    }
    // Bottom edge of the panel drawn this frame, or `otherwise` without one.
    float panelBottom(float otherwise) const { return m_panelBottom > 0.0f ? m_panelBottom : otherwise; }

private:
    static constexpr int kMaxCuts = 3;

    struct Cut {
        int   plane = 2;          // index into kPlanes: Front, Top, Right
        bool  shown = true;
        bool  flip = false;       // true: the side below `pos` is cut away, not the one above
        bool  placed = false;     // side and position chosen for the model on screen
        float pos = 0.0f;         // model coordinate along the plane's axis
        bool   arrowOn = false;   // arrow on screen this frame, from tail to head
        ImVec2 tail, head;
        bool   dragging = false;
        float  dragStartPos = 0.0f;
        ImVec2 dragStartMouse, dragPerPx;
    };

    static Vec3 normal(const Cut& cut);
    int  arrowAt(ImVec2 mouse) const;
    void place(const Renderer& renderer, Cut& cut);
    void addCut();
    void drawCut(const Renderer& renderer, int index, ImVec2 vr0, ImVec2 vr1);
    void drawPanel(AppState& st, const Renderer& renderer, const ImRect& room);
    bool drawCutControls(AppState& st, const Renderer& renderer, int index);
    void pushPlanes(Renderer& renderer) const;

    bool  m_active = false;
    bool  m_folded = false;
    bool  m_fill = true;
    int   m_count = 0;
    int   m_pointedAt = -1;       // cut whose controls are under the mouse
    float m_panelBottom = 0.0f;
    Cut   m_cuts[kMaxCuts];
    bool  m_envChecked = false;
};

}  // namespace ui
